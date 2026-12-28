/* bench_devices.h: USB devices other than the EarPods for the calculator's port (see bench_devices.cpp) */
#ifndef BENCH_DEVICES_H
#define BENCH_DEVICES_H
#include <stdint.h>
#include <vector>
#include <string>
enum DevAnswer { DEV_STALL, DEV_OK, DEV_SILENT, DEV_BABBLE };
bool bench_device_choose(const char *name, uint32_t seed);              /* false: there is no such device; "earpods": bench.cpp's own */
bool bench_device_odd(void);                                            /* one of these is chosen */
const char *bench_device_names(void);
unsigned bench_device_speed(void);                                      /* 0 full, 1 low, 2 high */
void bench_device_plugged(void);                                        /* it gets power: forgets everything */
DevAnswer bench_device_control(const uint8_t *setup, std::vector<uint8_t> &in, const std::vector<uint8_t> &out);
/* a packet of sound: true if it is what the chosen format wants; what the first two channels say in 16 bits is added to PCM */
bool bench_device_packet(unsigned ep, const std::vector<uint8_t> &d, std::vector<int16_t> &pcm);
unsigned bench_device_rate(void);
#endif
