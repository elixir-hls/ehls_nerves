/* /dev/ehls_usb, as the kernel's include/uapi/linux/ehls_usb.h (nerves_system_kr260): a USB device's bulk endpoint given to an
 * engine in the FPGA, until the file is closed. */
#include <linux/ioctl.h>
#include <linux/types.h>

struct ehls_usb_take {
    /* in: the numbers in /dev/bus/usb; the endpoint's address; `run`: the physical address of the engine's register, written 1
     * by EHLS_USB_RUN and 0 before the endpoint is taken back, which reads 0 once the engine makes no access any more */
    __u32 bus, device, interface, endpoint, buffers, buffer_size;
    __u64 run;
    /* out: physical addresses */
    __u64 transfer_ring, event_ring, buffer, doorbell, interrupter;
    __u32 doorbell_value, interrupter_number, event_trbs, reserved;
};

#define EHLS_USB_TAKE _IOWR('U', 0xe0, struct ehls_usb_take)
/* once per endpoint, an IN and an OUT of one interface at most; the argument is its address.
 * ENODEV when the endpoint has gone with its device, and its memory with it */
#define EHLS_USB_RUN _IO('U', 0xe1)
