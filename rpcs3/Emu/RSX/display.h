#pragma once

#ifdef _WIN32
#include <windows.h>
#elif defined(__APPLE__)
// nothing
#elif defined(HAVE_X11)
// Cannot include Xlib.h before Qt
// and we don't need all of Xlib anyway
using Display = struct _XDisplay;
using Window  = unsigned long;
#endif

#ifdef HAVE_WAYLAND
#include <wayland-client.h>
#endif

#ifdef _WIN32
using display_handle_t = HWND;
#elif defined(__APPLE__)
using display_handle_t = void*; // NSView
#else
#include <variant>
#ifdef RPCS3_PLATFORM_PS5
// The console has no window system: the picture goes out through VideoOut, shown to Vulkan as a display
// (VK_KHR_display), which needs no window handle.
struct ps5_display_t {};
#endif
using display_handle_t = std::variant<
#if defined(HAVE_X11) && defined(HAVE_WAYLAND)
	std::pair<Display*, Window>, std::pair<wl_display*, wl_surface*>
#elif defined(HAVE_X11)
	std::pair<Display*, Window>
#elif defined(HAVE_WAYLAND)
	std::pair<wl_display*, wl_surface*>
#elif defined(ANDROID)
	struct ANativeWindow*
#elif defined(RPCS3_PLATFORM_PS5)
	ps5_display_t
#endif
>;
#endif

using draw_context_t = void*;
