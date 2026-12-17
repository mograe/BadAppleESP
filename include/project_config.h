#pragma once

// The local override is intentionally excluded from Git.
#if __has_include("secrets.h")
#include "secrets.h"
#else
#include "secrets.example.h"
#endif

#include <driver/i2s_std.h>
// Older ESP-IDF SDKs exposed the singular spelling.
#ifndef I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG
#define I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG
#endif
