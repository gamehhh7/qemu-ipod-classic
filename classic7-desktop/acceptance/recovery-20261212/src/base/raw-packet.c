#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "hw/usb/raw-packet.h"
bool usb_raw_packet_dispatch(USBDevice *dev,USBPacket *packet)
{
    USBRawPacketClass *klass;
    if (!object_dynamic_cast(OBJECT(dev),TYPE_USB_RAW_PACKET)) { return false; }
    assert(qemu_mutex_iothread_locked());
    klass=USB_RAW_PACKET_GET_CLASS(USB_RAW_PACKET(dev));
    if (klass->handle_packet) { klass->handle_packet(dev,packet); }
    else { packet->status=USB_RET_STALL; }
    return true;
}
bool usb_raw_packet_cancel(USBDevice *dev,USBPacket *packet,bool was_async)
{
    USBRawPacketClass *klass;
    if (!object_dynamic_cast(OBJECT(dev),TYPE_USB_RAW_PACKET)) { return false; }
    assert(qemu_mutex_iothread_locked());
    klass=USB_RAW_PACKET_GET_CLASS(USB_RAW_PACKET(dev));
    if (klass->cancel_packet) { klass->cancel_packet(dev,packet,was_async); }
    return true;
}
void usb_raw_packet_terminal(USBDevice *dev,USBPacket *packet)
{
    USBRawPacketClass *klass;
    if(!object_dynamic_cast(OBJECT(dev),TYPE_USB_RAW_PACKET))return;
    assert(qemu_mutex_iothread_locked());
    klass=USB_RAW_PACKET_GET_CLASS(USB_RAW_PACKET(dev));
    if(klass->terminal_packet)klass->terminal_packet(dev,packet);
}
static const TypeInfo usb_raw_packet_info={
    .name=TYPE_USB_RAW_PACKET,
    .parent=TYPE_INTERFACE,
    .class_size=sizeof(USBRawPacketClass),
};
static void usb_raw_packet_register_types(void)
{
    type_register_static(&usb_raw_packet_info);
}
type_init(usb_raw_packet_register_types)
