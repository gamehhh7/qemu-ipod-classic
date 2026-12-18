# Windows PowerShell 5.1. No system-wide installs or changes to PATH.
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
if (-not [Environment]::Is64BitOperatingSystem) { throw 'Windows x64 is required.' }
$cache = $env:CLASSIC7_BUILD_CACHE
if (-not $cache) { $cache = Join-Path $env:LOCALAPPDATA 'Classic7\build' }
$cache = [IO.Path]::GetFullPath($cache)
$downloads = Join-Path $cache 'downloads'
[IO.Directory]::CreateDirectory($downloads) | Out-Null
$lock = (Get-Content -Raw -Encoding UTF8 -LiteralPath (Join-Path $PSScriptRoot 'dependencies.json') | ConvertFrom-Json).python
$zip = Join-Path $downloads ([IO.Path]::GetFileName($lock.url))
function Test-VerifiedPythonZip([string] $file) {
    if (-not [IO.File]::Exists($file)) { return $false }
    if ((Get-Item -LiteralPath $file).Length -ne $lock.size) { return $false }
    $hash = [Security.Cryptography.SHA256]::Create()
    $stream = [IO.File]::OpenRead($file)
    try {
        return ([BitConverter]::ToString($hash.ComputeHash($stream)).Replace('-', '') -eq $lock.sha256)
    } finally {
        $stream.Dispose()
        $hash.Dispose()
    }
}
if (-not (Test-VerifiedPythonZip $zip)) {
    if ($env:CLASSIC7_OFFLINE -eq '1') { throw "Offline cache missing or damaged: $zip" }
    Write-Host "Downloading the build interpreter from $($lock.url)"
    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
    $tmp = "$zip.$PID.part"
    try {
        foreach ($attempt in 1..3) {
            try {
                Invoke-WebRequest -UseBasicParsing -Uri $lock.url -OutFile $tmp -TimeoutSec 180
                if (-not (Test-VerifiedPythonZip $tmp)) { throw 'Python archive verification failed' }
                Move-Item -LiteralPath $tmp -Destination $zip -Force
                break
            } catch {
                if ($attempt -eq 3) { throw }
                Start-Sleep -Seconds $attempt
            }
        }
    } finally {
        if ([IO.File]::Exists($tmp)) { [IO.File]::Delete($tmp) }
    }
}
Add-Type -AssemblyName System.IO.Compression.FileSystem
$py = Join-Path $cache ('python-' + [guid]::NewGuid().ToString('N'))
# Always run a fresh copy from a hash-verified embedded distribution.
try {
    [IO.Compression.ZipFile]::ExtractToDirectory($zip, $py)
    $env:CLASSIC7_BUILD_CACHE = $cache
    & (Join-Path $py 'python.exe') -X utf8 -B (Join-Path $PSScriptRoot 'build.py') @args
    $code = $LASTEXITCODE
} finally {
    if ([IO.Directory]::Exists($py) -and [IO.Path]::GetDirectoryName($py) -eq $cache) {
        [IO.Directory]::Delete($py, $true)
    }
}
exit $code
