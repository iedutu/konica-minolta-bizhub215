//
// Encode scanned pages with Apple's ImageIO / CoreGraphics.
//
// Copyright 2026 The bizhub215-app authors.
// SPDX-License-Identifier: GPL-3.0-or-later
//

#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include "imageout.h"
#include <stdlib.h>
#include <string.h>


const char *
km_image_mime(km_image_format_t format)
{
  switch (format)
  {
    case KM_IMAGE_JPEG : return ("image/jpeg");
    case KM_IMAGE_PNG :  return ("image/png");
    case KM_IMAGE_TIFF : return ("image/tiff");
    case KM_IMAGE_PDF :  return ("application/pdf");
  }
  return ("application/octet-stream");
}


static void
release_pixels(void *info, const void *data, size_t size)
{
  (void)data;
  (void)size;
  free(info);
}


//
// 'make_cgimage()' - Wrap the pixels in a CGImage.
//

static CGImageRef
make_cgimage(const km_image_t *img, bool for_jpeg)
{
  CGColorSpaceRef	cs;
  CGDataProviderRef	provider;
  CGImageRef		image;
  unsigned char		*copy = NULL;
  size_t		bpl = img->bytes_per_line;
  int			bits = img->bits;
  CGFloat		decode1[2] = { 1.0, 0.0 };	// 1 = black for bilevel

  // JPEG has no 1-bit mode: expand bilevel to 8-bit gray.
  if (bits == 1 && for_jpeg)
  {
    size_t	y, x;

    bpl = (size_t)img->width;
    if ((copy = malloc(bpl * (size_t)img->height)) == NULL)
      return (NULL);

    for (y = 0; y < (size_t)img->height; y ++)
    {
      const unsigned char *src = img->pixels + y * img->bytes_per_line;
      unsigned char	  *dst = copy + y * bpl;

      for (x = 0; x < (size_t)img->width; x ++)
        dst[x] = (src[x >> 3] & (0x80 >> (x & 7))) ? 0 : 255;
    }
    bits = 8;
  }

  if (copy)
    provider = CGDataProviderCreateWithData(copy, copy, bpl * (size_t)img->height, release_pixels);
  else
    provider = CGDataProviderCreateWithData(NULL, img->pixels, img->bytes_per_line * (size_t)img->height, NULL);

  if (img->components == 3)
    cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  else
    cs = CGColorSpaceCreateWithName(kCGColorSpaceGenericGrayGamma2_2);

  image = CGImageCreate((size_t)img->width, (size_t)img->height, (size_t)bits, (size_t)(bits * img->components), bpl, cs, kCGImageAlphaNone | kCGBitmapByteOrderDefault, provider, bits == 1 ? decode1 : NULL, false, kCGRenderingIntentDefault);

  CGColorSpaceRelease(cs);
  CGDataProviderRelease(provider);
  return (image);
}


//
// 'encode_raster()' - JPEG, PNG or TIFF through ImageIO.
//

static NSData *
encode_raster(CGImageRef image, CFStringRef uti, const km_image_t *img, int quality)
{
  NSMutableData		*out = [NSMutableData data];
  CGImageDestinationRef	dest = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)out, uti, 1, NULL);
  NSDictionary		*props;

  if (!dest)
    return (nil);

  props = @{
    (__bridge NSString *)kCGImageDestinationLossyCompressionQuality: @(quality / 100.0),
    (__bridge NSString *)kCGImagePropertyDPIWidth: @(img->dpi),
    (__bridge NSString *)kCGImagePropertyDPIHeight: @(img->dpi)
  };

  CGImageDestinationAddImage(dest, image, (__bridge CFDictionaryRef)props);
  if (!CGImageDestinationFinalize(dest))
    out = nil;
  CFRelease(dest);
  return (out);
}


unsigned char *
km_image_encode(const km_image_t *img, km_image_format_t format, int quality, size_t *length)
{
  @autoreleasepool
  {
    NSData	*data = nil;
    CGImageRef	image;

    *length = 0;

    if (quality < 1 || quality > 100)
      quality = 85;

    switch (format)
    {
      case KM_IMAGE_JPEG :
          if ((image = make_cgimage(img, true)) != NULL)
          {
            data = encode_raster(image, (__bridge CFStringRef)UTTypeJPEG.identifier, img, quality);
            CGImageRelease(image);
          }
          break;

      case KM_IMAGE_PNG :
      case KM_IMAGE_TIFF :
          if ((image = make_cgimage(img, false)) != NULL)
          {
            data = encode_raster(image, (__bridge CFStringRef)(format == KM_IMAGE_PNG ? UTTypePNG : UTTypeTIFF).identifier, img, quality);
            CGImageRelease(image);
          }
          break;

      case KM_IMAGE_PDF :
          {
            // Gray/color pages go in as JPEG (CoreGraphics embeds the JPEG
            // stream unchanged); bilevel pages stay 1-bit, losslessly.
            CGImageRef	page = NULL;

            if (img->bits == 1)
            {
              page = make_cgimage(img, false);
            }
            else if ((image = make_cgimage(img, true)) != NULL)
            {
              NSData *jpeg = encode_raster(image, (__bridge CFStringRef)UTTypeJPEG.identifier, img, quality);
              CGImageRelease(image);

              if (jpeg)
              {
                CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)jpeg, NULL);
                if (src)
                {
                  page = CGImageSourceCreateImageAtIndex(src, 0, NULL);
                  CFRelease(src);
                }
              }
            }

            if (page)
            {
              NSMutableData	*out = [NSMutableData data];
              CGDataConsumerRef	consumer = CGDataConsumerCreateWithCFData((__bridge CFMutableDataRef)out);
              CGRect		box = CGRectMake(0, 0, img->width * 72.0 / img->dpi, img->height * 72.0 / img->dpi);
              NSDictionary	*info = @{ (__bridge NSString *)kCGPDFContextCreator: @"bizhub215-app" };
              CGContextRef	ctx = CGPDFContextCreate(consumer, &box, (__bridge CFDictionaryRef)info);

              if (ctx)
              {
                CGPDFContextBeginPage(ctx, NULL);
                CGContextDrawImage(ctx, box, page);
                CGPDFContextEndPage(ctx);
                CGPDFContextClose(ctx);
                CGContextRelease(ctx);
                data = out;
              }
              CGDataConsumerRelease(consumer);
              CGImageRelease(page);
            }
          }
          break;
    }

    if (!data || data.length == 0)
      return (NULL);

    unsigned char *bytes = malloc(data.length);
    if (bytes)
    {
      memcpy(bytes, data.bytes, data.length);
      *length = data.length;
    }
    return (bytes);
  }
}
