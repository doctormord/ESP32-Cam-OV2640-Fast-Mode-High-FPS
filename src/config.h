#pragma once
// ---------- Wi-Fi ----------
// Access point (default, like the previous firmware)
#ifndef AP_SSID
#define AP_SSID      "CORIOLIS-CAM"
#endif
#define AP_PASS      "coriolis"    // "" = open network; otherwise min. 8 characters
#define AP_CHANNEL   0             // 0 = auto (least busy of 1/6/11), or fixed 1..13

// Optional: join an existing network instead (leave STA_SSID empty to use AP mode)
#define STA_SSID     ""
#define STA_PASS     ""

// ---------- Defaults (can be changed in the web UI and saved) ----------
#define DEF_FPS        15.0f   // target fps; exactly steady when it divides the sensor rate (HVGA@24MHz: 30/15/10/7.5/6/5)
#define DEF_FRAMESIZE  FRAMESIZE_HVGA   // 480x320 (always use the symbol – enum values differ between camera driver versions)
#define DEF_QUALITY    12      // JPEG 4..63 (lower = better quality, bigger frames)
#define DEF_XCLK       24      // sensor clock in MHz; sensor frame rate scales with it.
                               // Measured on the test board (AP on ch 6): 8/12/24 MHz clean,
                               // 10/16/20 MHz disturb Wi-Fi (ping 60-1000 ms, frames lost).

#define MAX_STREAM_CLIENTS 3
#define MAX_JPEG_BYTES (256 * 1024)
