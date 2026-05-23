#pragma once

#define WIN32_LEAN_AND_MEAN             // Exclude rarely-used stuff from Windows headers
#define NOMINMAX                        // Prevent windows.h from defining min/max macros that
                                        // collide with std::chrono::time_point::min() and friends.
// Windows Header Files
#include <windows.h>
