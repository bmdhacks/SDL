/*
  SDL2 backend - Vulkan support
*/
#ifndef SDL_sdl2vulkan_h
#define SDL_sdl2vulkan_h

#include "SDL_internal.h"

#if defined(SDL_VIDEO_DRIVER_SDL2) && defined(SDL_VIDEO_VULKAN)

#include "../SDL_sysvideo.h"

/* True while Vulkan surfaces come from SDL2 (the SDL2 window then needs SDL2_WINDOW_VULKAN) */
extern bool SDL2_Vulkan_UsesSDL2(void);

/* In "display" mode: drops DRM master on SDL2's display fds so the Vulkan driver can take the display */
extern void SDL2_Vulkan_ReleaseDisplay(void);

extern bool SDL2_Vulkan_LoadLibrary_Impl(SDL_VideoDevice *_this, const char *path);
extern void SDL2_Vulkan_UnloadLibrary_Impl(SDL_VideoDevice *_this);
extern char const * const *SDL2_Vulkan_GetInstanceExtensions_Impl(SDL_VideoDevice *_this, Uint32 *count);
extern bool SDL2_Vulkan_CreateSurface_Impl(SDL_VideoDevice *_this, SDL_Window *window, VkInstance instance,
                                           const struct VkAllocationCallbacks *allocator, VkSurfaceKHR *surface);
extern void SDL2_Vulkan_DestroySurface_Impl(SDL_VideoDevice *_this, VkInstance instance, VkSurfaceKHR surface,
                                            const struct VkAllocationCallbacks *allocator);

#endif

#endif /* SDL_sdl2vulkan_h */
