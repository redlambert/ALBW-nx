// albw-nx: HD texture packs in Citra's format (tex1_WxH_HASH_FMT.png), see texpack.c.
#pragma once
#include <stddef.h>
#include <stdint.h>

// Scans dir (and its subfolders) for pack PNGs, converting any new or changed PNG once into a
// ready-to-upload file in dir/.cache (shrunk to at most max_scale times the original size, BC3).
// Returns the number of textures ready.
int texpack_scan(const char* dir, int max_scale);

// The size a texture will be uploaded at (after shrinking; multiples of 4).
void texpack_size(int i, uint32_t* w, uint32_t* h);

// The texture as BC3 blocks, block rows from the bottom (row 0 = t 0, as the renderer's own
// images), texpack_bytes(i) long. The caller frees it. 0 if the file could not be read.
uint8_t* texpack_pixels(int i);
size_t texpack_bytes(int i);

// For the log: the texture's hash, size and format; and 1 the first time a texture is used.
const char* texpack_name(int i);
int texpack_first_use(int i);

// Whether any pack texture has this size and format (a cheap check before hashing).
int texpack_wants(uint32_t w, uint32_t h, uint32_t fmt);

// The pack texture that replaces this PICA texture (raw bytes as in guest memory), or -1.
int texpack_match(const uint8_t* raw, uint32_t fmt, uint32_t w, uint32_t h);

// Citra's hashes, exposed for tests.
uint64_t texpack_cityhash64(const uint8_t* s, size_t len);
size_t texpack_citra_linear(const uint8_t* src, uint32_t fmt, uint32_t w, uint32_t h, uint8_t* out);
