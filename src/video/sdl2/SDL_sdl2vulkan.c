/*
  SDL2 backend - Vulkan support

  Two ways to get a Vulkan surface, picked when the Vulkan library is loaded:

  - "sdl2": forward to the host SDL2's Vulkan functions. Works when that SDL2 was built with Vulkan
    support for its video driver (e.g. KMSDRM). The SDL2 window is then created with SDL2_WINDOW_VULKAN.
  - "display": load the Vulkan loader ourselves and present directly to the display with VK_KHR_display,
    for host SDL2 builds without Vulkan support (e.g. fbdev/Mali drivers). SDL2 still provides input.

  SDL3SHIM_VULKAN=sdl2|display forces one of them; by default "sdl2" is tried first.
  With "display", SDL_VULKAN_DISPLAY selects the display index, as with SDL3's KMSDRM driver.
*/
#include "SDL_internal.h"

#if defined(SDL_VIDEO_DRIVER_SDL2) && defined(SDL_VIDEO_VULKAN)

#include "../SDL_vulkan_internal.h"
#include "SDL_sdl2video.h"
#include "SDL_sdl2vulkan.h"

#include <dirent.h>
#include <stdlib.h> /* getenv() */
#include <sys/ioctl.h>
#include <unistd.h>

#define SDL2_WINDOW_VULKAN 0x10000000
#define SDL2_WINDOWPOS_CENTERED 0x2FFF0000

#define DEFAULT_VULKAN_LOADER "libvulkan.so.1"

typedef enum
{
    SDL2_VULKAN_NONE,
    SDL2_VULKAN_SDL2,
    SDL2_VULKAN_DISPLAY
} SDL2_VulkanMode;

static SDL2_VulkanMode vulkan_mode = SDL2_VULKAN_NONE;

/* Instance extensions reported by SDL2, kept so the returned list stays valid */
#define MAX_SDL2_EXTENSIONS 16
static const char *sdl2_extensions[MAX_SDL2_EXTENSIONS];
static Uint32 sdl2_extension_count = 0;

/*
 * DRM master. A KMSDRM SDL2 opens the display node at video init and, as its first opener, holds DRM
 * master on it. VK_KHR_display needs master on the Vulkan driver's own fd to set the mode, and SDL2
 * only drops it for windows of its own Vulkan (which such an SDL2 may lack). So in "display" mode we
 * drop it on SDL2's fds: the DRM card nodes open when the Vulkan library is loaded, before any
 * Vulkan instance (and so before the driver's own fds) can exist.
 */
#define SDL2_DRM_IOCTL_DROP_MASTER _IO('d', 0x1f)
#define MAX_SDL2_DRM_FDS 8
static int sdl2_drm_fds[MAX_SDL2_DRM_FDS];
static int sdl2_drm_fd_count = 0;

static bool SDL2_Vulkan_IsDRMCard(int fd)
{
    char link[64], target[256];
    SDL_snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    const ssize_t len = readlink(link, target, sizeof(target) - 1);
    if (len <= 0) {
        return false;
    }
    target[len] = '\0';
    return SDL_strncmp(target, "/dev/dri/card", 13) == 0;
}

static void SDL2_Vulkan_FindSDL2DRMFds(void)
{
    sdl2_drm_fd_count = 0;
    DIR *dir = opendir("/proc/self/fd");
    if (!dir) {
        return;
    }
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL && sdl2_drm_fd_count < MAX_SDL2_DRM_FDS) {
        const int fd = SDL_atoi(entry->d_name);
        if (entry->d_name[0] != '.' && fd != dirfd(dir) && SDL2_Vulkan_IsDRMCard(fd)) {
            sdl2_drm_fds[sdl2_drm_fd_count++] = fd;
        }
    }
    closedir(dir);
}

void SDL2_Vulkan_ReleaseDisplay(void)
{
    if (vulkan_mode != SDL2_VULKAN_DISPLAY) {
        return;
    }
    for (int i = 0; i < sdl2_drm_fd_count; i++) {
        /* Only fds that still are DRM nodes: a closed one's number may have been reused */
        if (SDL2_Vulkan_IsDRMCard(sdl2_drm_fds[i]) && ioctl(sdl2_drm_fds[i], SDL2_DRM_IOCTL_DROP_MASTER, 0) == 0) {
            SDL_Log("SDL2 backend: released DRM master on SDL2's display fd %d for the Vulkan driver", sdl2_drm_fds[i]);
        }
    }
}

bool SDL2_Vulkan_UsesSDL2(void)
{
    return vulkan_mode == SDL2_VULKAN_SDL2;
}

static bool SDL2_Vulkan_SetLoaderFunctions(SDL_VideoDevice *_this, SDL_FunctionPointer vkGetInstanceProcAddr)
{
    _this->vulkan_config.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
    if (!vkGetInstanceProcAddr) {
        return SDL_SetError("Failed to find vkGetInstanceProcAddr in the Vulkan loader");
    }

    _this->vulkan_config.vkEnumerateInstanceExtensionProperties =
        (SDL_FunctionPointer)((PFN_vkGetInstanceProcAddr)vkGetInstanceProcAddr)(
            VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties");
    if (!_this->vulkan_config.vkEnumerateInstanceExtensionProperties) {
        return SDL_SetError("Failed to find vkEnumerateInstanceExtensionProperties in the Vulkan loader");
    }
    return true;
}

static bool SDL2_Vulkan_LoadThroughSDL2(SDL_VideoDevice *_this, const char *path)
{
    if (!SDL2_Vulkan_LoadLibrary || !SDL2_Vulkan_GetVkGetInstanceProcAddr || !SDL2_Vulkan_UnloadLibrary ||
        !SDL2_Vulkan_GetInstanceExtensions || !SDL2_Vulkan_CreateSurface) {
        return SDL_SetError("The host SDL2 has no Vulkan functions");
    }

    if (SDL2_Vulkan_LoadLibrary(path) != 0) {
        return SDL_SetError("SDL2 could not load Vulkan: %s", SDL2_GetError ? SDL2_GetError() : "unknown");
    }

    if (!SDL2_Vulkan_SetLoaderFunctions(_this, (SDL_FunctionPointer)SDL2_Vulkan_GetVkGetInstanceProcAddr())) {
        SDL2_Vulkan_UnloadLibrary();
        return false;
    }

    /* SDL2 accepts a NULL window here; the list only depends on its video driver */
    unsigned int count = 0;
    if (!SDL2_Vulkan_GetInstanceExtensions(NULL, &count, NULL) || count > MAX_SDL2_EXTENSIONS ||
        !SDL2_Vulkan_GetInstanceExtensions(NULL, &count, sdl2_extensions)) {
        const char *error = SDL2_GetError ? SDL2_GetError() : "unknown";
        SDL2_Vulkan_UnloadLibrary();
        return SDL_SetError("SDL2 has no Vulkan instance extensions: %s", error);
    }
    sdl2_extension_count = count;

    return true;
}

static bool SDL2_Vulkan_LoadForDisplay(SDL_VideoDevice *_this, const char *path)
{
    if (!path) {
        path = SDL_GetHint(SDL_HINT_VULKAN_LIBRARY);
    }
    if (!path) {
        path = DEFAULT_VULKAN_LOADER;
    }

    _this->vulkan_config.loader_handle = SDL_LoadObject(path);
    if (!_this->vulkan_config.loader_handle) {
        return false;
    }

    if (!SDL2_Vulkan_SetLoaderFunctions(_this, SDL_LoadFunction(_this->vulkan_config.loader_handle, "vkGetInstanceProcAddr"))) {
        goto fail;
    }

    Uint32 extension_count = 0;
    VkExtensionProperties *extensions = SDL_Vulkan_CreateInstanceExtensionsList(
        (PFN_vkEnumerateInstanceExtensionProperties)_this->vulkan_config.vkEnumerateInstanceExtensionProperties,
        &extension_count);
    if (!extensions) {
        goto fail;
    }

    bool has_surface = false;
    bool has_display = false;
    for (Uint32 i = 0; i < extension_count; i++) {
        if (SDL_strcmp(VK_KHR_SURFACE_EXTENSION_NAME, extensions[i].extensionName) == 0) {
            has_surface = true;
        } else if (SDL_strcmp(VK_KHR_DISPLAY_EXTENSION_NAME, extensions[i].extensionName) == 0) {
            has_display = true;
        }
    }
    SDL_free(extensions);

    if (!has_surface) {
        SDL_SetError("Installed Vulkan doesn't implement the " VK_KHR_SURFACE_EXTENSION_NAME " extension");
        goto fail;
    }
    if (!has_display) {
        SDL_SetError("Installed Vulkan doesn't implement the " VK_KHR_DISPLAY_EXTENSION_NAME " extension");
        goto fail;
    }

    SDL_strlcpy(_this->vulkan_config.loader_path, path, SDL_arraysize(_this->vulkan_config.loader_path));
    return true;

fail:
    SDL_UnloadObject(_this->vulkan_config.loader_handle);
    _this->vulkan_config.loader_handle = NULL;
    return false;
}

bool SDL2_Vulkan_LoadLibrary_Impl(SDL_VideoDevice *_this, const char *path)
{
    if (vulkan_mode != SDL2_VULKAN_NONE) {
        return SDL_SetError("Vulkan already loaded");
    }

    const char *forced = getenv("SDL3SHIM_VULKAN");
    const bool allow_sdl2 = !forced || SDL_strcasecmp(forced, "display") != 0;
    const bool allow_display = !forced || SDL_strcasecmp(forced, "sdl2") != 0;

    if (allow_sdl2) {
        if (SDL2_Vulkan_LoadThroughSDL2(_this, path)) {
            SDL_Log("SDL2 backend: Vulkan surfaces come from SDL2");
            vulkan_mode = SDL2_VULKAN_SDL2;
            return true;
        }
        if (!allow_display) {
            return false;
        }
        SDL_Log("SDL2 backend: %s; presenting through VK_KHR_display instead", SDL_GetError());
    }

    if (!SDL2_Vulkan_LoadForDisplay(_this, path)) {
        return false;
    }
    SDL_Log("SDL2 backend: Vulkan surfaces come from VK_KHR_display");
    vulkan_mode = SDL2_VULKAN_DISPLAY;
    SDL2_Vulkan_FindSDL2DRMFds();
    SDL2_Vulkan_ReleaseDisplay();
    return true;
}

void SDL2_Vulkan_UnloadLibrary_Impl(SDL_VideoDevice *_this)
{
    if (vulkan_mode == SDL2_VULKAN_SDL2) {
        SDL2_Vulkan_UnloadLibrary();
        sdl2_extension_count = 0;
    } else if (vulkan_mode == SDL2_VULKAN_DISPLAY && _this->vulkan_config.loader_handle) {
        SDL_UnloadObject(_this->vulkan_config.loader_handle);
        _this->vulkan_config.loader_handle = NULL;
    }
    vulkan_mode = SDL2_VULKAN_NONE;
    sdl2_drm_fd_count = 0;
}

char const * const *SDL2_Vulkan_GetInstanceExtensions_Impl(SDL_VideoDevice *_this, Uint32 *count)
{
    static const char *const display_extensions[] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_KHR_DISPLAY_EXTENSION_NAME,
    };

    if (vulkan_mode == SDL2_VULKAN_SDL2) {
        if (count) {
            *count = sdl2_extension_count;
        }
        return sdl2_extensions;
    }

    if (count) {
        *count = SDL_arraysize(display_extensions);
    }
    return display_extensions;
}

/* SDL2 only makes Vulkan surfaces for windows created with SDL2_WINDOW_VULKAN */
static bool SDL2_Vulkan_EnsureVulkanWindow(SDL_Window *window, SDL_WindowData *data)
{
    if (!SDL2_GetWindowFlags || (SDL2_GetWindowFlags(data->sdl2_window) & SDL2_WINDOW_VULKAN)) {
        return true;
    }

    int w = 0, h = 0;
    if (SDL2_GetWindowSize) {
        SDL2_GetWindowSize(data->sdl2_window, &w, &h);
    }
    Uint32 sdl2_flags = SDL2_GetWindowFlags(data->sdl2_window) & ~SDL2_WINDOW_OPENGL;

    if (data->sdl2_gl_context && SDL2_GL_DeleteContext) {
        SDL2_GL_DeleteContext(data->sdl2_gl_context);
        data->sdl2_gl_context = NULL;
    }
    SDL2_DestroyWindow(data->sdl2_window);

    data->sdl2_window = SDL2_CreateWindow(window->title ? window->title : "",
                                          SDL2_WINDOWPOS_CENTERED, SDL2_WINDOWPOS_CENTERED,
                                          w > 0 ? w : window->w, h > 0 ? h : window->h,
                                          sdl2_flags | SDL2_WINDOW_VULKAN);
    if (!data->sdl2_window) {
        return SDL_SetError("Failed to recreate SDL2 window with VULKAN: %s",
                            SDL2_GetError ? SDL2_GetError() : "unknown");
    }
    if (SDL2_GetWindowID) {
        data->sdl2_window_id = SDL2_GetWindowID(data->sdl2_window);
    }
    return true;
}

bool SDL2_Vulkan_CreateSurface_Impl(SDL_VideoDevice *_this, SDL_Window *window, VkInstance instance,
                                    const struct VkAllocationCallbacks *allocator, VkSurfaceKHR *surface)
{
    if (!_this->vulkan_config.vkGetInstanceProcAddr) {
        return SDL_SetError("Vulkan is not loaded");
    }

    if (vulkan_mode == SDL2_VULKAN_DISPLAY) {
        return SDL_Vulkan_Display_CreateSurface(_this->vulkan_config.vkGetInstanceProcAddr, instance, allocator, surface);
    }

    /* SDL2 takes no allocator; the surface is then destroyed with the default one as well */
    SDL_WindowData *data = window->internal;
    if (!data || !data->sdl2_window) {
        return SDL_SetError("No SDL2 window for Vulkan surface creation");
    }
    if (!SDL2_Vulkan_EnsureVulkanWindow(window, data)) {
        return false;
    }
    if (!SDL2_Vulkan_CreateSurface(data->sdl2_window, instance, surface)) {
        return SDL_SetError("SDL2_Vulkan_CreateSurface failed: %s", SDL2_GetError ? SDL2_GetError() : "unknown");
    }
    return true;
}

void SDL2_Vulkan_DestroySurface_Impl(SDL_VideoDevice *_this, VkInstance instance, VkSurfaceKHR surface,
                                     const struct VkAllocationCallbacks *allocator)
{
    if (_this->vulkan_config.vkGetInstanceProcAddr) {
        SDL_Vulkan_DestroySurface_Internal(_this->vulkan_config.vkGetInstanceProcAddr, instance, surface,
                                           vulkan_mode == SDL2_VULKAN_SDL2 ? NULL : allocator);
    }
}

#endif /* SDL_VIDEO_DRIVER_SDL2 && SDL_VIDEO_VULKAN */
