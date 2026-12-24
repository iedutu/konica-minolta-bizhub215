//
// Encode scanned pages with Apple's ImageIO / CoreGraphics.
//
// Copyright 2026 The bizhub215-app authors.
// SPDX-License-Identifier: GPL-3.0-or-later
//

#ifndef KM_IMAGEOUT_H
#  define KM_IMAGEOUT_H
#  include <stdbool.h>
#  include <stddef.h>

typedef enum km_image_format_e
{
  KM_IMAGE_JPEG,
  KM_IMAGE_PNG,
  KM_IMAGE_TIFF,
  KM_IMAGE_PDF
} km_image_format_t;

typedef struct km_image_s		// Packed, top-down pixels
{
  int		width, height;
  int		components;		// 1 = gray, 3 = RGB
  int		bits;			// 8, or 1 for bilevel (1 = black)
  size_t	bytes_per_line;
  int		dpi;
  unsigned char	*pixels;
} km_image_t;

// Encode one page; returns malloc'ed bytes (caller frees) or NULL.
// quality is 0..100 for JPEG (and JPEG inside PDF).
extern unsigned char	*km_image_encode(const km_image_t *img, km_image_format_t format, int quality, size_t *length);

extern const char	*km_image_mime(km_image_format_t format);

#endif // !KM_IMAGEOUT_H
