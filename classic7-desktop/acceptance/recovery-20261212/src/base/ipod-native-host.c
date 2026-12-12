/*
 * ipod-native-host.c - default-off native observation transport.
 *
 * This is the only file in the candidate that knows about the machine. It does
 * exactly three things:
 *
 *   1. reads its own opt-in environment variables (default: disabled),
 *   2. builds the minimal host-side CARRIER the bridge needs in order to be a
 *      realized USBDevice (a USBBus plus one port -- see the note below),
 *   3. hands the bridge and the machine's real controller to the native server,
 *      which attaches its QIO sources to the DEFAULT GMainContext and lets the
 *      NORMAL qemu-system-arm main loop dispatch them.
 *
 * WHY A BUS IS NOT A SECOND CONTROLLER
 *   USBBus is a qbus: a device-tree container, not an emulated host controller.
 *   It contains no HCD, no packet scheduler, no port state machine of its own
 *   beyond the free/used port lists in hw/usb/bus.c, and nothing polls it. The
 *   only USB controller in the system remains the machine's IPodClassicUSBState
 *   at USBOTG_MEM_BASE with IRQ 19 and the guest RAM windows. The bridge is a
 *   USBDevice and QEMU requires every realized USBDevice to sit on a bus; the
 *   carrier is that requirement, nothing more. In particular this file does NOT
 *   create a controller, does NOT map MMIO, does NOT connect an IRQ, and does
 *   NOT allocate RAM.
 *
 * WHAT THIS FILE DOES NOT DO
 *   It never programs a model register, never writes guest memory, never touches
 *   the CPU, and never fabricates a completion. All of that is refused
 *   structurally by the native mode of hw/usb/ipod-host-server.c.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the Free
 * Software Foundation; either version 2 of the License, or (at your option)
 * any later version.
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/notify.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "sysemu/sysemu.h"
#include "hw/qdev-core.h"
#include "hw/usb.h"
#include "hw/usb/ipod-native-host.h"
#include "hw/usb/ipod-raw-packet-bridge.h"
#include "hw/usb/ipod-host-server.h"
#include "hw/arm/ipod_classic/ipod_classic_usb.h"

/* Defaults. Both are overridable, both are printed in the freeze manifest. */
#define NATIVE_HOST_DEFAULT_PORT         45117u
#define NATIVE_HOST_DEFAULT_LIFETIME_MS  360000u

/*
 * Carrier state. Deliberately file-scope and never freed: the transport lives
 * for the whole process and is torn down by its own watchdog or the QEMU exit
 * notifier, not by machine finalize (which can run after the main loop is gone).
 */
static struct {
    bool requested;          /* env said enable */
    bool attached;           /* listener is up and the owner is registered */
    IPodClassicUSBState *controller;
    USBBus *bus;
    USBPort *port;
    USBDevice *bridge;
    IPodHostServer *server;
    Notifier init_notifier;
    uint16_t port_number;
    uint32_t lifetime_ms;
} native_host;

/*
 * The carrier bus has no host controller behaviour at all. USBBusOps only
 * carries companion registration and endpoint wakeup, neither of which this
 * carrier supports; leaving both NULL means nothing can be delegated to it.
 */
static USBBusOps native_bus_ops;

/*
 * Port ops. complete() is the only one that could be reached from the dormant
 * usb_packet_complete() path; it records nothing and reports nothing because
 * there is no status/data producer in this slice. wakeup() is likewise inert.
 */
static void native_port_attach(USBPort *port) { }
static void native_port_detach(USBPort *port) { }

static void native_port_complete(USBPort *port, USBPacket *p)
{
    /*
     * A port completion means the core finished a packet. In this slice the only
     * packets that exist are SETUP tokens whose retirement is already reported
     * through the owner callback, and parked IN tokens that never complete. No
     * status or data completion is ever produced, so there is nothing to do
     * here -- and nothing to invent.
     */
}

static USBPortOps native_port_ops = {
    .attach = native_port_attach,
    .detach = native_port_detach,
    .complete = native_port_complete,
};

static bool env_is_one(const char *name)
{
    const char *v = getenv(name);

    return v && !strcmp(v, "1");
}

static uint32_t env_u32(const char *name, uint32_t fallback)
{
    const char *v = getenv(name);
    unsigned long long parsed;
    char *end = NULL;

    if (!v || !*v) {
        return fallback;
    }
    parsed = g_ascii_strtoull(v, &end, 0);
    if (!end || *end || parsed == 0 || parsed > 0xffffffffULL) {
        return fallback;
    }
    return (uint32_t)parsed;
}

/*
 * Build the carrier, the bridge and the native server, then start listening.
 * Called from the machine-init-done notifier so the machine is fully built.
 */
static void native_host_attach_now(void)
{
    Error *err = NULL;
    IPodHostServer *srv;
    int rc;

    if (native_host.attached || !native_host.controller) {
        return;
    }

    /*
     * Carrier bus. Hosted on the controller DeviceState purely so the qbus has
     * an owner inside the machine tree; it grants the bus no access to the
     * controller.
     */
    native_host.bus = g_new0(USBBus, 1);
    usb_bus_new(native_host.bus, sizeof(*native_host.bus), &native_bus_ops,
                DEVICE(native_host.controller));

    native_host.port = g_new0(USBPort, 1);
    usb_register_port(native_host.bus, native_host.port, NULL, 0,
                      &native_port_ops, USB_SPEED_MASK_FULL);

    native_host.bridge = USB_DEVICE(qdev_new(TYPE_IPOD_RAW_PACKET_BRIDGE));
    if (!ipod_raw_bridge_configure(native_host.bridge, native_host.controller,
                                   USB_SPEED_FULL, &err)) {
        error_reportf_err(err, "native host: bridge configure failed: ");
        goto fail;
    }
    if (!usb_realize_and_unref(native_host.bridge, native_host.bus, &err)) {
        error_reportf_err(err, "native host: bridge realize failed: ");
        native_host.bridge = NULL;
        goto fail;
    }
    usb_device_attach(native_host.bridge, &err);
    if (err) {
        error_reportf_err(err, "native host: bridge attach failed: ");
        goto fail;
    }
    usb_device_reset(native_host.bridge);

    srv = ipod_host_server_new_native(native_host.bridge, native_host.controller,
                                      IPOD_NATIVE_HOST_IDENTITY,
                                      native_host.port_number,
                                      native_host.lifetime_ms, &err);
    if (!srv) {
        error_reportf_err(err, "native host: server create failed: ");
        goto fail;
    }
    rc = ipod_host_server_start(srv, &err);
    if (rc < 0) {
        error_reportf_err(err, "native host: listen failed: ");
        ipod_host_server_destroy(srv, NULL);
        goto fail;
    }
    rc = ipod_host_server_attach(srv, &err);
    if (rc != 0) {
        error_reportf_err(err, "native host: attach failed: ");
        ipod_host_server_destroy(srv, NULL);
        goto fail;
    }

    native_host.server = srv;
    native_host.attached = true;
    /*
     * One line, on stderr, so the launcher can find the port without guessing
     * and a log reader can tell the transport apart from the machine.
     */
    fprintf(stderr, "native-host: listening on 127.0.0.1:%u identity=0x%llx "
                    "lifetime_ms=%u mode=native synthetic_ram=none\n",
            (unsigned)native_host.port_number,
            (unsigned long long)IPOD_NATIVE_HOST_IDENTITY,
            (unsigned)native_host.lifetime_ms);
    fflush(stderr);
    return;

fail:
    /*
     * A transport failure must never take the machine down: the candidate has to
     * boot exactly like the unmodified build when the transport cannot come up.
     */
    fprintf(stderr, "native-host: transport NOT attached; machine continues "
                    "unmodified\n");
    fflush(stderr);
}

static void native_host_init_notify(Notifier *notifier, void *data)
{
    native_host_attach_now();
}

bool ipod_native_host_maybe_attach(struct IPodClassicUSBState *controller,
                                   Error **errp)
{
    if (!env_is_one("IPOD_USB_NATIVE_HOST")) {
        /* Default: off. Nothing is allocated, registered or opened. */
        return false;
    }
    if (!controller) {
        error_setg(errp, "native host requires a realized controller");
        return false;
    }
    if (native_host.requested) {
        return native_host.attached;
    }

    native_host.requested = true;
    native_host.controller = controller;
    native_host.port_number =
        (uint16_t)env_u32("IPOD_USB_NATIVE_PORT", NATIVE_HOST_DEFAULT_PORT);
    native_host.lifetime_ms =
        env_u32("IPOD_USB_NATIVE_LIFETIME_MS", NATIVE_HOST_DEFAULT_LIFETIME_MS);

    /*
     * Defer the actual attach until the machine is fully built. The notifier
     * fires immediately if the machine is already past PHASE_MACHINE_READY, so
     * registration order does not matter.
     */
    native_host.init_notifier.notify = native_host_init_notify;
    qemu_add_machine_init_done_notifier(&native_host.init_notifier);

    fprintf(stderr, "native-host: requested (port=%u lifetime_ms=%u); attach "
                    "deferred to machine-init-done\n",
            (unsigned)native_host.port_number,
            (unsigned)native_host.lifetime_ms);
    fflush(stderr);
    return true;
}

bool ipod_native_host_is_attached(void)
{
    return native_host.attached;
}
