#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int fb_file_count(void);
const char* fb_file_name(int idx);
const char* fb_file_needle(int idx);
int fb_edit_file(int idx, const uint8_t* orig, uint32_t olen, uint8_t* out, uint32_t cap, char* err, size_t err_cap);
int fb_edit_prog(const uint8_t* prog, uint32_t proglen, const uint8_t* orig, uint32_t olen, uint8_t* out, uint32_t cap, char* err, size_t err_cap);
int fb_patch_settings_screen(const uint8_t* orig, uint32_t olen, uint8_t* out, uint32_t cap, int* out_wp_patched, char* err, size_t err_cap);
int fb_compact_homescreen(const uint8_t* orig, uint32_t olen, uint8_t* out, uint32_t cap, char* err, size_t err_cap);
int fb_compact_app_tile(const uint8_t* orig, uint32_t olen, uint8_t* out, uint32_t cap, char* err, size_t err_cap);
int fb_vise_homescreen_patch(const uint8_t* orig, uint32_t olen, uint8_t* out, uint32_t cap, char* err, size_t err_cap);

#ifdef __cplusplus
}
#endif
