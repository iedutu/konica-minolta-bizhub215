// Developer check of the USB transport: list, device ID, scanner status, PJL back channel.
#include "../src/usbio.h"
#include <stdio.h>
#include <string.h>
static void dump(const char *t, const unsigned char *b, ssize_t n) { printf("%s (%zd):", t, n); for (ssize_t i = 0; i < n && i < 64; i ++) printf(" %02x", b[i]); puts(""); }
int main(int argc, char *argv[]) {
  km_usb_info_t info[4]; int n = km_usb_list(info, 4); char err[256];
  for (int i = 0; i < n; i ++) printf("found: %s serial=%s\n", info[i].product, info[i].serial);
  if (!n) return 1;
  km_usb_t *p = km_usb_open(info[0].serial, KM_USB_IF_PRINTER, err, sizeof(err));
  if (!p) { printf("printer open: %s\n", err); } else {
    char id[1024]; printf("device id: %s\n", km_usb_device_id(p, id, sizeof(id)) ? id : "(none)");
    if (argc > 1 && !strcmp(argv[1], "pjl")) {
      const char *q = "\033%-12345X@PJL\r\n@PJL INFO ID\r\n@PJL INFO STATUS\r\n@PJL INFO CONFIG\r\n\033%-12345X";
      bool to; ssize_t w = km_usb_write(p, q, strlen(q), 5, &to); printf("pjl write %zd\n", w);
      unsigned char buf[4096];
      for (int k = 0; k < 4; k ++) { ssize_t r = km_usb_read(p, buf, sizeof(buf), 3, &to); if (r <= 0) { printf("read: %s\n", to ? "timeout" : km_usb_error(p)); break; } fwrite(buf, 1, r, stdout); puts(""); }
    }
    km_usb_close(p);
  }
  km_usb_t *s = km_usb_open(info[0].serial, KM_USB_IF_SCANNER, err, sizeof(err));
  if (!s) { printf("scanner open: %s\n", err); return 1; }
  unsigned char cmd[64] = {3, 0x0d, 0x0b}, buf[512]; bool to;
  km_usb_write(s, cmd, 64, 3, &to); ssize_t r = km_usb_read(s, buf, 512, 3, &to); dump("scanner status", buf, r);
  km_usb_close(s); return 0; }
