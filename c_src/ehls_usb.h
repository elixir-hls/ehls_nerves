/* /dev/ehls_usb, as the kernel's include/uapi/linux/ehls_usb.h (nerves_system_kr260): a USB device's bulk endpoint given to an
 * engine in the FPGA, until the file is closed. */
#include <linux/ioctl.h>
#include <linux/types.h>

struct ehls_usb_take {
    /* in: the numbers in /dev/bus/usb; the endpoint's address; `stop`: the physical address of a register that is written 0
     * before the endpoint is taken back, and reads 0 once the engine makes no access any more */
    __u32 bus, device, interface, endpoint, buffers, buffer_size;
    __u64 stop;
    /* out: physical addresses */
    __u64 transfer_ring, event_ring, buffer, doorbell, interrupter;
    __u32 doorbell_value, interrupter_number, event_trbs, reserved;
};

#define EHLS_USB_TAKE _IOWR('U', 0xe0, struct ehls_usb_take)
