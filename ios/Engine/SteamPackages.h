#pragma once
#include <stddef.h>

// Valve's client packages: a .zip, or a .zip.vz (VZip: an LZMA stream around a repacked zip, with a CRC-32 and the
// unpacked size in its footer). Both return 0, or -1 with a message in error.

// Unwraps a .zip.vz into a plain zip, checking the footer's size and CRC-32.
int pinguin_steam_unwrap(const char *vz, const char *zip, char *error, size_t capacity);
// Extracts a package zip into dest (the Steam directory). Entries use '\\' or '/'; absolute paths, "..", hard links
// and symbolic links leaving the directory are refused.
int pinguin_steam_extract(const char *zip, const char *dest, char *error, size_t capacity);
