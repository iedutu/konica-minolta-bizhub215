//
// USB transport for the bizhub 215 on IOUSBHost.framework (macOS 10.15+).
//
// No kernel extension, no DriverKit extension and no libusb: the copier's
// interfaces have no kernel driver attached, so a normal user process may
// take ownership of them through IOUSBHost.
//
// Copyright 2026 The bizhub215-app authors.
// SPDX-License-Identifier: GPL-3.0-or-later
//

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/usb/USBSpec.h>
#import <IOKit/usb/IOUSBLib.h>
#import <IOUSBHost/IOUSBHost.h>
#include "usbio.h"
#include <string.h>


struct km_usb_s
{
  IOUSBHostInterface	*itf;		// Claimed interface
  IOUSBHostPipe		*out;		// Bulk OUT pipe
  IOUSBHostPipe		*in;		// Bulk IN pipe
  int			number;		// Interface number
  char			error[256];	// Last error
};


static void	set_error(char *dst, size_t dstsize, NSString *what, NSError *error);


//
// 'copy_string()' - Copy a string property of a registry entry.
//

static bool
copy_string(io_service_t service, CFStringRef key, char *buf, size_t bufsize)
{
  CFTypeRef value = IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
  bool ok = false;

  if (value && CFGetTypeID(value) == CFStringGetTypeID())
    ok = CFStringGetCString((CFStringRef)value, buf, (CFIndex)bufsize, kCFStringEncodingUTF8);
  if (value)
    CFRelease(value);
  if (!ok && bufsize)
    *buf = '\0';
  return (ok);
}


//
// 'km_usb_list()' - Find attached copiers.
//

int
km_usb_list(km_usb_info_t *info, int max)
{
  @autoreleasepool
  {
    NSMutableDictionary	*match = [(__bridge_transfer NSDictionary *)IOServiceMatching("IOUSBHostDevice") mutableCopy];
    io_iterator_t	iter;
    io_service_t	service;
    int			count = 0;

    match[@"IOPropertyMatch"] = @{ @"idVendor": @KM_USB_VENDOR_ID, @"idProduct": @KM_USB_PRODUCT_ID };

    if (IOServiceGetMatchingServices(kIOMainPortDefault, (__bridge_retained CFDictionaryRef)match, &iter) != KERN_SUCCESS)
      return (0);

    while ((service = IOIteratorNext(iter)) != IO_OBJECT_NULL)
    {
      if (count < max)
      {
        memset(info + count, 0, sizeof(km_usb_info_t));
        if (!copy_string(service, CFSTR(kUSBSerialNumberString), info[count].serial, sizeof(info[count].serial)))
          copy_string(service, CFSTR("USB Serial Number"), info[count].serial, sizeof(info[count].serial));
        if (!copy_string(service, CFSTR(kUSBProductString), info[count].product, sizeof(info[count].product)))
          copy_string(service, CFSTR("USB Product Name"), info[count].product, sizeof(info[count].product));
        count ++;
      }
      IOObjectRelease(service);
    }

    IOObjectRelease(iter);
    return (count);
  }
}


//
// 'find_interface()' - Find the interface service of a copier.
//

static io_service_t
find_interface(const char *serial, int number)
{
  NSMutableDictionary	*match = [(__bridge_transfer NSDictionary *)IOServiceMatching("IOUSBHostInterface") mutableCopy];
  io_iterator_t		iter;
  io_service_t		service, found = IO_OBJECT_NULL;

  match[@"IOPropertyMatch"] = @{ @"idVendor": @KM_USB_VENDOR_ID, @"idProduct": @KM_USB_PRODUCT_ID, @"bInterfaceNumber": @(number) };

  if (IOServiceGetMatchingServices(kIOMainPortDefault, (__bridge_retained CFDictionaryRef)match, &iter) != KERN_SUCCESS)
    return (IO_OBJECT_NULL);

  while (!found && (service = IOIteratorNext(iter)) != IO_OBJECT_NULL)
  {
    char	devserial[64] = "";
    io_service_t parent = IO_OBJECT_NULL;

    if (serial && *serial && IORegistryEntryGetParentEntry(service, kIOServicePlane, &parent) == KERN_SUCCESS)
    {
      if (!copy_string(parent, CFSTR(kUSBSerialNumberString), devserial, sizeof(devserial)))
        copy_string(parent, CFSTR("USB Serial Number"), devserial, sizeof(devserial));
      IOObjectRelease(parent);
    }

    if (!serial || !*serial || !strcmp(serial, devserial))
      found = service;
    else
      IOObjectRelease(service);
  }

  IOObjectRelease(iter);
  return (found);
}


//
// 'km_usb_open()' - Claim an interface.
//

km_usb_t *
km_usb_open(const char *serial, int number, char *err, size_t errlen)
{
  @autoreleasepool
  {
    io_service_t	service;
    NSError		*error = nil;
    km_usb_t		*usb;
    IOUSBHostInterface	*itf;

    if ((service = find_interface(serial, number)) == IO_OBJECT_NULL)
    {
      snprintf(err, errlen, "bizhub 215 not found on USB (is it switched on and connected?)");
      return (NULL);
    }

    itf = [[IOUSBHostInterface alloc] initWithIOService:service options:IOUSBHostObjectInitOptionsNone queue:nil error:&error interestHandler:nil];
    IOObjectRelease(service);

    if (!itf)
    {
      set_error(err, errlen, @"Unable to claim the USB interface", error);
      return (NULL);
    }

    if ((usb = calloc(1, sizeof(km_usb_t))) == NULL)
    {
      [itf destroy];
      snprintf(err, errlen, "Out of memory");
      return (NULL);
    }

    usb->number = number;

    // Find the bulk pipes for this interface...
    const IOUSBInterfaceDescriptor *idesc = itf.interfaceDescriptor;
    const IOUSBConfigurationDescriptor *cdesc = itf.configurationDescriptor;
    const IOUSBEndpointDescriptor *edesc = NULL;
    uint8_t out_addr = 0, in_addr = 0;

    while ((edesc = IOUSBGetNextEndpointDescriptor(cdesc, idesc, (const IOUSBDescriptorHeader *)edesc)) != NULL)
    {
      if ((edesc->bmAttributes & 3) != kIOUSBEndpointTypeBulk)
        continue;

      if (edesc->bEndpointAddress & 0x80)
      {
        // The scanner answers on 0x85, not on its first IN pipe (0x84).
        if (number == KM_USB_IF_SCANNER ? edesc->bEndpointAddress == 0x85 : !in_addr)
          in_addr = edesc->bEndpointAddress;
      }
      else if (!out_addr)
        out_addr = edesc->bEndpointAddress;
    }

    if (out_addr)
      usb->out = [itf copyPipeWithAddress:out_addr error:&error];
    if (in_addr)
      usb->in = [itf copyPipeWithAddress:in_addr error:&error];

    if (!usb->out)
    {
      set_error(err, errlen, @"USB interface has no usable OUT pipe", error);
      [itf destroy];
      free(usb);
      return (NULL);
    }

    usb->itf = itf;
    return (usb);
  }
}


//
// 'km_usb_close()' - Release an interface.
//

void
km_usb_close(km_usb_t *usb)
{
  if (!usb)
    return;

  @autoreleasepool
  {
    usb->out = nil;
    usb->in  = nil;
    [usb->itf destroy];
    usb->itf = nil;
  }

  free(usb);
}


//
// 'transfer()' - Run one synchronous bulk transfer.
//

static ssize_t
transfer(km_usb_t *usb, IOUSBHostPipe *pipe, void *buf, size_t len, double timeout, bool *timed_out, bool is_write)
{
  @autoreleasepool
  {
    NSError	*error = nil;
    NSUInteger	done = 0;
    NSMutableData *data;

    if (timed_out)
      *timed_out = false;

    if (!pipe)
    {
      snprintf(usb->error, sizeof(usb->error), "No %s pipe on this interface", is_write ? "OUT" : "IN");
      return (-1);
    }

    data = is_write ? [NSMutableData dataWithBytes:buf length:len] : [NSMutableData dataWithLength:len];

    if (![pipe sendIORequestWithData:data bytesTransferred:&done completionTimeout:timeout error:&error])
    {
      if (error.code == kIOReturnTimeout || error.code == kIOUSBTransactionTimeout)
      {
        if (timed_out)
          *timed_out = true;
        snprintf(usb->error, sizeof(usb->error), "USB %s timed out", is_write ? "write" : "read");
        return (-1);
      }

      if (error.code == kIOUSBPipeStalled)
        [pipe clearStallWithError:nil];

      set_error(usb->error, sizeof(usb->error), is_write ? @"USB write failed" : @"USB read failed", error);
      return (-1);
    }

    if (!is_write && done)
      memcpy(buf, data.bytes, done);

    return ((ssize_t)done);
  }
}


ssize_t
km_usb_write(km_usb_t *usb, const void *buf, size_t len, double timeout, bool *timed_out)
{
  return (transfer(usb, usb->out, (void *)buf, len, timeout, timed_out, true));
}


ssize_t
km_usb_read(km_usb_t *usb, void *buf, size_t len, double timeout, bool *timed_out)
{
  return (transfer(usb, usb->in, buf, len, timeout, timed_out, false));
}


//
// 'km_usb_device_id()' - Get the IEEE-1284 device ID (USB printer class).
//

bool
km_usb_device_id(km_usb_t *usb, char *buf, size_t bufsize)
{
  @autoreleasepool
  {
    NSMutableData	*data = [NSMutableData dataWithLength:1024];
    NSUInteger		done = 0;
    NSError		*error = nil;
    IOUSBDeviceRequest	req;
    const unsigned char	*p;
    size_t		len;

    if (bufsize)
      *buf = '\0';

    req.bmRequestType = 0xa1;	// Device-to-host, class, interface
    req.bRequest      = 0;	// GET_DEVICE_ID
    req.wValue        = 0;
    req.wIndex        = (uint16_t)(usb->number << 8);
    req.wLength       = (uint16_t)data.length;

    if (![usb->itf sendDeviceRequest:req data:data bytesTransferred:&done completionTimeout:2.0 error:&error] || done < 2)
      return (false);

    p   = data.bytes;
    len = ((size_t)p[0] << 8) | p[1];	// Big-endian length including itself
    if (len > done)
      len = done;
    if (len < 2)
      return (false);
    len -= 2;
    if (len >= bufsize)
      len = bufsize - 1;
    memcpy(buf, p + 2, len);
    buf[len] = '\0';
    return (true);
  }
}


//
// 'km_usb_port_status()' - GET_PORT_STATUS (USB printer class).
//

int
km_usb_port_status(km_usb_t *usb)
{
  @autoreleasepool
  {
    NSMutableData	*data = [NSMutableData dataWithLength:1];
    NSUInteger		done = 0;
    IOUSBDeviceRequest	req;

    req.bmRequestType = 0xa1;	// Device-to-host, class, interface
    req.bRequest      = 1;	// GET_PORT_STATUS
    req.wValue        = 0;
    req.wIndex        = (uint16_t)usb->number;
    req.wLength       = 1;

    if (![usb->itf sendDeviceRequest:req data:data bytesTransferred:&done completionTimeout:2.0 error:nil] || done < 1)
      return (-1);

    return (((const unsigned char *)data.bytes)[0]);
  }
}


const char *
km_usb_error(km_usb_t *usb)
{
  return (usb ? usb->error : "");
}


//
// 'set_error()' - Format an NSError into a C string.
//

static void
set_error(char *dst, size_t dstsize, NSString *what, NSError *error)
{
  NSString *s = error ? [NSString stringWithFormat:@"%@: %@ (0x%08lx)", what, error.localizedDescription, (long)error.code] : what;

  if (dstsize)
    [s getCString:dst maxLength:dstsize encoding:NSUTF8StringEncoding];
}
