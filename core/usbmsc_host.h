#ifndef USBMSC_HOST_H
#define USBMSC_HOST_H
extern int usbmsc_busy;
bool usbmsc_command(const char *line);
void usbmsc_host_timer();
#endif
