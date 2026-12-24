#pragma once

#if defined (_WIN32)
#include "swapchain_win32.hpp"
#elif defined (ANDROID)
#include "swapchain_android.hpp"
#elif defined (__APPLE__)
#include "swapchain_macos.hpp"
#elif defined (RPCS3_PLATFORM_PS5)
#include "swapchain_ps5.hpp"
#else // Both linux and BSD families
#include "swapchain_unix.hpp"
#endif
