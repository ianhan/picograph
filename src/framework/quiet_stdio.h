#pragma once

// Used only by PICOGRAPH_LOGGING=OFF builds, on firmware/library sources.
// Include the declarations before replacing console calls. Buffer formatting
// (snprintf, etc.) remains available for device status and on-screen text.
#ifdef __cplusplus
// <cstdio> undefines printf, so load it before installing the quiet macro.
#include <cstdio>
#else
#include <stdio.h>
#endif

#define printf(...) ((void)0)
