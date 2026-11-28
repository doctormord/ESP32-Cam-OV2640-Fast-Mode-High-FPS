// SteadyCam additions to esp32-camera (see library.json). Set the tunables before esp_camera_init().
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

extern size_t steady_cam_jpeg_half_cnt;        // number of DMA half buffers (upstream 8)
extern size_t steady_cam_jpeg_nodes_per_half;  // 2048-byte DMA nodes per half buffer (upstream 2 -> 1 kB JPEG per event)
extern int steady_cam_jpeg_sm2;                  // 1 = JPEG with 2 DMA bytes per camera byte (upstream 4)
extern UBaseType_t steady_cam_task_prio;       // cam_task priority (upstream configMAX_PRIORITIES - 2)
extern volatile uint32_t steady_cam_dma_eof_count;  // DMA half-buffer interrupts since boot
extern volatile uint32_t steady_cam_vsync_count;    // VSYNC interrupts since boot

#ifdef __cplusplus
}
#endif
