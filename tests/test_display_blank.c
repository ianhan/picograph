/* Exercise the production libdlo blanking API with a recording USB transport. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "dlo_structs.h"
#include "dlo_usb.h"

static unsigned char sent[512];
static size_t sent_bytes;
static unsigned writes;
static bool fail_write;

dlo_retcode_t dlo_usb_write(dlo_device_t *dev)
{
    ++writes;
    if (fail_write) return dlo_err_bad_device;
    size_t n = dev->bufptr - dev->buffer;
    assert(sent_bytes + n <= sizeof(sent));
    memcpy(sent + sent_bytes, dev->buffer, n);
    sent_bytes += n;
    dev->bufptr = dev->buffer;
    return dlo_ok;
}

int main(void)
{
    char buffer[64];
    dlo_device_t dev = {0};
    dev.buffer = dev.bufptr = buffer;
    dev.bufend = buffer + sizeof(buffer);
    dlo_dev_t uid = (dlo_dev_t)&dev;
    assert(dlo_set_blank(0, true) == dlo_err_bad_device);
    assert(dlo_set_blank(uid, true) == dlo_err_bad_mode);
    dev.mode.view.width = 640;
    dev.mode.view.height = 480;
    dev.mode.view.base = 614400;
    dlo_mode_t saved_mode = dev.mode;
    const unsigned char expected[] = {
        0xaf, 0x20, 0xff, 0,
        0xaf, 0x20, 0x1f, 1,
        0xaf, 0x20, 0xff, 0xff,
        0xaf, 0x6a, 0, 0, 0, 1, 0, 0, 0
    };
    assert(dlo_set_blank(uid, true) == dlo_ok);
    assert(dev.video_blanked && writes == 1 && sent_bytes == sizeof(expected));
    assert(!memcmp(sent, expected, sizeof(expected)));
    assert(!memcmp(&saved_mode, &dev.mode, sizeof(saved_mode)));
    assert(dlo_set_blank(uid, true) == dlo_ok && writes == 1);
    // Force a preflush: a pending command stream leaves too little room.
    memset(buffer, 0xaf, 50);
    dev.bufptr = buffer + 50;
    assert(dlo_set_blank(uid, false) == dlo_ok && writes == 3);
    assert(!dev.video_blanked && sent_bytes == 92);
    assert(sent[78] == 0); // unblank value in the final 21-byte command
    assert(!memcmp(&saved_mode, &dev.mode, sizeof(saved_mode)));
    // A failed submission must not record success; retry emits the command.
    fail_write = true;
    assert(dlo_set_blank(uid, true) != dlo_ok && !dev.video_blanked);
    fail_write = false;
    assert(dlo_set_blank(uid, true) == dlo_ok && dev.video_blanked);
    puts("DisplayLink blanking: PASS (21-byte command, no pixel payload/mode/base changes, retry)");
}
