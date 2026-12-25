#ifndef NQGUARD_GPU_H
#define NQGUARD_GPU_H

#include <stddef.h>
#include <stdint.h>

struct gpu;
struct gpu_wake;

struct gpu *gpu_open(char *err, size_t errlen);
void gpu_close(struct gpu *gpu);
int gpu_driver_install(char *err, size_t errlen);
int gpu_driver_uninstall(char *err, size_t errlen);
uint16_t gpu_device_id(const struct gpu *gpu);
uint8_t gpu_revision(const struct gpu *gpu);
uint32_t gpu_pci_address(const struct gpu *gpu);
uint64_t gpu_bar5(const struct gpu *gpu);
const char *gpu_backend_name(const struct gpu *gpu);

int gpu_mmio_read(struct gpu *gpu, uint32_t offset, uint32_t *value);
int gpu_mmio_write(struct gpu *gpu, uint32_t offset, uint32_t value);

int gpu_wake_start(struct gpu_wake **out, uint16_t device_id);
void gpu_wake_touch(struct gpu_wake *wake);
void gpu_wake_stop(struct gpu_wake *wake);

#endif
