// Developer check of the scanner module: scantest dpi gray|color|lineart [platen|adf] out.pnm
#include "../src/scanner.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
int main(int argc, char *argv[]) {
  if (argc < 5) { fputs("usage: scantest dpi gray|color|lineart platen|adf out.pnm\n", stderr); return 1; }
  char err[256]; km_scanner_t *sc = km_scanner_open_usb(NULL, err, sizeof(err));
  if (!sc) { printf("open: %s\n", err); return 1; }
  unsigned char st[11]; km_scanner_status(sc, st); printf("status:"); for (int i = 0; i < 11; i ++) printf(" %02x", st[i]); puts("");
  km_scan_params_t p = { atoi(argv[1]), !strcmp(argv[2], "color") ? KM_SCAN_COLOR : !strcmp(argv[2], "lineart") ? KM_SCAN_LINEART : KM_SCAN_GRAY,
                         !strcmp(argv[3], "adf") ? KM_SCAN_ADF : KM_SCAN_PLATEN, 5, 4960, 7016 };
  km_scan_geometry_t g; time_t t0 = time(NULL);
  if (!km_scanner_start(sc, &p, &g)) { printf("start: %s\n", km_scanner_error(sc)); return 1; }
  printf("geometry: data %d lines %d ppl %d bpl %zu total %zu\n", g.data_pixels, g.lines, g.pixels_per_line, g.scan_bytes_per_line, g.total_bytes);
  unsigned char *img = km_scanner_read_page(sc, &g, NULL, NULL);
  if (!img) { printf("read: %s\n", km_scanner_error(sc)); return 1; }
  printf("read in %lds\n", (long)(time(NULL) - t0));
  FILE *f = fopen(argv[4], "wb"); int w = g.pixels_per_line;
  if (p.color == KM_SCAN_COLOR) { fprintf(f, "P6 %d %d 255\n", w, g.lines);
    for (int y = 0; y < g.lines; y ++) { unsigned char *r = img + y * g.scan_bytes_per_line; for (int x = 0; x < w; x ++) { fputc(r[x], f); fputc(r[g.data_pixels + x], f); fputc(r[2 * g.data_pixels + x], f); } } }
  else if (p.color == KM_SCAN_GRAY) { fprintf(f, "P5 %d %d 255\n", w, g.lines); for (int y = 0; y < g.lines; y ++) fwrite(img + y * g.scan_bytes_per_line, 1, w, f); }
  else { fprintf(f, "P4 %d %d\n", w, g.lines); for (int y = 0; y < g.lines; y ++) fwrite(img + y * g.scan_bytes_per_line, 1, (w + 7) / 8, f); }
  fclose(f);
  time_t t1 = time(NULL); bool ok = km_scanner_wait_ready(sc, 40); printf("ready again: %d after %lds\n", ok, (long)(time(NULL) - t1));
  km_scanner_close(sc); return 0; }
