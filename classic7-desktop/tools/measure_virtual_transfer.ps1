# Test a new file on one live, specifically identified USB/IP Classic only.
# Keep the file for a second, independent read from the overlay after ejection.
[CmdletBinding(DefaultParameterSetName="Write")]
param(
    [Parameter(Mandatory)][string]$Witness,
    [Parameter(Mandatory)][string]$OutputPath,
    [Parameter(ParameterSetName="Write")][ValidateRange(1048576,33554432)][int]$ByteCount = 1048576,
    [Parameter(Mandatory, ParameterSetName="Read")][string]$ReadManifest,
    [string]$Python = $(if ($env:CLASSIC7_PYTHON) { $env:CLASSIC7_PYTHON } else { 'python.exe' })
)
$ErrorActionPreference = 'Stop'
if ($ByteCount % 65536) { throw 'Choose a multiple of 64 KiB' }
$report = [IO.Path]::GetFullPath($OutputPath)
if ([IO.File]::Exists($report) -or [IO.Path]::GetExtension($report) -ne '.json') {
    throw 'Choose a new JSON report'
}
$prior = Get-Content -LiteralPath $Witness -Raw -Encoding UTF8 | ConvertFrom-Json
if ($prior.virtual_usb.Count -ne 1 -or $prior.virtual_disks.Count -ne 1) {
    throw 'Expected a witness for exactly one virtual iPod and one disk'
}
$guid = ([string]$prior.virtual_usb[0].instance).Split('\')[-1]
if ($guid -notmatch '^[A-F0-9]{16}$') { throw 'Invalid device GUID' }

function Get-ConfirmedClassicVolume {
    $inventory = Join-Path $PSScriptRoot 'virtual_pnp_inventory.py'
    $capture = & $Python -B $inventory - --require-disk $guid
    if ($LASTEXITCODE -ne 0) { throw 'Current virtual USB parent or disk cannot be verified' }
    $live = $capture | ConvertFrom-Json
    $instance = $live.virtual_disks[0].instance
    if ($instance -ne $prior.virtual_disks[0].instance -or
        $live.virtual_usb[0].instance -ne $prior.virtual_usb[0].instance) {
        throw 'Device changed since the witness was taken'
    }
    $drives = @(Get-CimInstance Win32_DiskDrive | Where-Object { $_.PNPDeviceID -eq $instance })
    if ($drives.Count -ne 1 -or $drives[0].BytesPerSector -ne 4096) {
        throw 'Unexpected virtual disk geometry'
    }
    $parts = @(Get-Partition -DiskNumber $drives[0].Index | Where-Object { $_.Size -eq 8589934592 })
    if ($parts.Count -ne 1) { throw 'Expected the dedicated 8 GiB partition' }
    $volumes = @($parts | Get-Volume | Where-Object { $_.DriveLetter -and $_.FileSystem -eq 'FAT32' })
    if ($volumes.Count -ne 1 -or $volumes[0].Path -notmatch '^\\\\\?\\Volume\{[A-Fa-f0-9-]+\}\\$') {
        throw 'Missing mounted FAT32 volume GUID'
    }
    return $volumes[0]
}

function Get-BufferSha256([byte[]]$Bytes) {
    $hash = [Security.Cryptography.SHA256]::Create()
    try { return [BitConverter]::ToString($hash.ComputeHash($Bytes)).Replace('-', '').ToLowerInvariant() }
    finally { $hash.Dispose() }
}

$volume = Get-ConfirmedClassicVolume
if ([IO.Path]::GetPathRoot($report) -eq ([string]$volume.DriveLetter + ':\')) {
    throw 'Keep the report off the test volume'
}
# Use the volume GUID so that reassignment of a drive letter cannot redirect I/O.
$readOnly = $PSCmdlet.ParameterSetName -eq 'Read'
if ($readOnly) {
    $record = Get-Content -LiteralPath $ReadManifest -Raw -Encoding UTF8 | ConvertFrom-Json
    $name = [IO.Path]::GetFileName($record.file)
    if (!$record.success -or $record.virtual_pnp -ne $prior.virtual_disks[0].instance -or
        $name -cnotmatch '^Codex-transfer-[a-f0-9]{32}\.bin$' -or
        $record.sha256 -cnotmatch '^[a-f0-9]{64}$' -or
        $record.bytes -lt 1048576 -or $record.bytes -gt 33554432) {
        throw 'Expected a completed test on the same virtual iPod'
    }
    $ByteCount = [int]$record.bytes
    $expected = $record.sha256
} else {
    $name = 'Codex-transfer-' + [Guid]::NewGuid().ToString('N') + '.bin'
    $content = [byte[]]::new($ByteCount)
    $random = [Security.Cryptography.RandomNumberGenerator]::Create()
    try { $random.GetBytes($content) } finally { $random.Dispose() }
    $expected = Get-BufferSha256 $content
}
$file = $volume.Path + $name
$result = @{
    utc_start = [DateTime]::UtcNow.ToString('o')
    virtual_pnp = $prior.virtual_disks[0].instance
    file = $file
    bytes = $ByteCount
    physical_devices_touched = $false
    read_only = $readOnly
    success = $false
}
try {
    if (!$readOnly) {
        $timer = [Diagnostics.Stopwatch]::StartNew()
        $stream = [IO.FileStream]::new($file, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write,
            [IO.FileShare]::Read, 65536, [IO.FileOptions]::WriteThrough)
        try {
            for ($at = 0; $at -lt $ByteCount; $at += 65536) {
                $stream.Write($content, $at, 65536)
            }
            $stream.Flush($true)
        } finally {
            $stream.Dispose()
        }
        $timer.Stop()
        $result.write_flush_seconds = $timer.Elapsed.TotalSeconds
        $result.write_bytes_per_second = $ByteCount / $result.write_flush_seconds
    }
    $timer = [Diagnostics.Stopwatch]::StartNew()
    $reader = [IO.File]::OpenRead($file)
    try {
        if ($reader.Length -ne $ByteCount) { throw 'Test file size changed' }
        $back = [byte[]]::new($ByteCount)
        $offset = 0
        while ($offset -lt $ByteCount) {
            $n = $reader.Read($back, $offset, $ByteCount - $offset)
            if ($n -eq 0) { throw 'Short volume read' }
            $offset += $n
        }
    } finally {
        $reader.Dispose()
    }
    $timer.Stop()
    $result.readback_seconds_including_os_cache = $timer.Elapsed.TotalSeconds
    $result.sha256 = Get-BufferSha256 $back
    if ($result.sha256 -ne $expected) { throw 'Windows readback mismatch' }
    $result.success = $true
} catch {
    $result.error = $_.Exception.Message
    throw
} finally {
    $result.utc_end = [DateTime]::UtcNow.ToString('o')
    $json = $result | ConvertTo-Json -Depth 5
    $writer = [IO.File]::Open($report, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write)
    try {
        $encoded = [Text.Encoding]::UTF8.GetBytes($json)
        $writer.Write($encoded, 0, $encoded.Length)
    } finally {
        $writer.Dispose()
    }
}
$json
