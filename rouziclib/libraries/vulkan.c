#ifdef RL_VULKAN

#include "../graphics/drawqueue/vulkan/drawqueue.comp.spv.h"


typedef struct
{
	int32_t width;
	int32_t height;
	int32_t sector_width;
	int32_t sector_size;
	uint32_t random_seed;
	uint32_t output_flags;		// 1: BGRA byte order, 2: no dithering
	uint32_t layer_count;		// the layers composited at the start, see vk_layer_add()
	float output_gamma_inv;		// the gamma output transfer's exponent (1/2.2), 0 for sRGB
	float layer_map[RL_VK_MAX_LAYERS][4];
	uint32_t layer_flags[RL_VK_MAX_LAYERS];
	uint32_t layer_offset[RL_VK_MAX_LAYERS];	// the rasters' offsets in the resource buffer, read from there without textures
} vk_drawq_constants_t;		// 128 bytes, the shader's push constant block (std430), the size every GPU allows

const char *get_vk_error_string(VkResult err)
{
	// Return names for core and swapchain results used by this backend
	switch (err)
	{
		case VK_SUCCESS: return "VK_SUCCESS";
		case VK_NOT_READY: return "VK_NOT_READY";
		case VK_TIMEOUT: return "VK_TIMEOUT";
		case VK_EVENT_SET: return "VK_EVENT_SET";
		case VK_EVENT_RESET: return "VK_EVENT_RESET";
		case VK_INCOMPLETE: return "VK_INCOMPLETE";
		case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
		case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
		case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
		case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
		case VK_ERROR_MEMORY_MAP_FAILED: return "VK_ERROR_MEMORY_MAP_FAILED";
		case VK_ERROR_LAYER_NOT_PRESENT: return "VK_ERROR_LAYER_NOT_PRESENT";
		case VK_ERROR_EXTENSION_NOT_PRESENT: return "VK_ERROR_EXTENSION_NOT_PRESENT";
		case VK_ERROR_FEATURE_NOT_PRESENT: return "VK_ERROR_FEATURE_NOT_PRESENT";
		case VK_ERROR_INCOMPATIBLE_DRIVER: return "VK_ERROR_INCOMPATIBLE_DRIVER";
		case VK_ERROR_TOO_MANY_OBJECTS: return "VK_ERROR_TOO_MANY_OBJECTS";
		case VK_ERROR_FORMAT_NOT_SUPPORTED: return "VK_ERROR_FORMAT_NOT_SUPPORTED";
		case VK_ERROR_FRAGMENTED_POOL: return "VK_ERROR_FRAGMENTED_POOL";
		case VK_ERROR_SURFACE_LOST_KHR: return "VK_ERROR_SURFACE_LOST_KHR";
		case VK_ERROR_NATIVE_WINDOW_IN_USE_KHR: return "VK_ERROR_NATIVE_WINDOW_IN_USE_KHR";
		case VK_SUBOPTIMAL_KHR: return "VK_SUBOPTIMAL_KHR";
		case VK_ERROR_OUT_OF_DATE_KHR: return "VK_ERROR_OUT_OF_DATE_KHR";
		default: return "Unknown Vulkan error";
	}
}

// Presentation timing is enabled where its times are CLOCK_MONOTONIC, which is read to say how long ago a frame was shown
#if defined(__ANDROID__) || defined(__linux__)
#define RL_VK_DISPLAY_TIMING
#include <time.h>
static uint64_t vk_monotonic_ns()
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t) ts.tv_sec * 1000000000ull + (uint64_t) ts.tv_nsec;
}
#endif

// Set when the chain is deliberately left unrotated for the compositor, which Android then reports as suboptimal on every frame
static int vk_compositor_rotates;

// Set when the surface's native window was destroyed, as when an Android app goes to the background, until a new surface is made
static int vk_surface_lost;

static VkResult vk_create_surface();

static uint32_t vk_find_memory_type(uint32_t type_bits, VkMemoryPropertyFlags properties)
{
	VkPhysicalDeviceMemoryProperties memory_properties;

	// Find the first compatible heap exposing every requested property
	vkGetPhysicalDeviceMemoryProperties(fb->vk.gpu, &memory_properties);
	for (uint32_t i=0; i < memory_properties.memoryTypeCount; i++)
		if ((type_bits & (1u << i)) && (memory_properties.memoryTypes[i].propertyFlags & properties)==properties)
			return i;

	return UINT32_MAX;
}

static void vk_destroy_buffer(vk_buffer_t *buffer)
{
	// Release a mapped buffer and clear all ownership state
	if (buffer->mapped && buffer->memory)
		vkUnmapMemory(fb->vk.device, buffer->memory);
	if (buffer->buffer)
		vkDestroyBuffer(fb->vk.device, buffer->buffer, NULL);
	if (buffer->memory)
		vkFreeMemory(fb->vk.device, buffer->memory, NULL);
	memset(buffer, 0, sizeof(*buffer));
}

static VkResult vk_create_buffer(vk_buffer_t *buffer, VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags properties, int map)
{
	VkResult ret;
	VkMemoryRequirements requirements;
	uint32_t memory_type;
	VkBufferCreateInfo buffer_info = { .sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size=MAXN(size, 4), .usage=usage, .sharingMode=VK_SHARING_MODE_EXCLUSIVE };

	// Create the buffer before selecting memory compatible with its requirements
	memset(buffer, 0, sizeof(*buffer));
	ret = vkCreateBuffer(fb->vk.device, &buffer_info, NULL, &buffer->buffer);
	VK_ERR_RET("vkCreateBuffer", ret);
	vkGetBufferMemoryRequirements(fb->vk.device, buffer->buffer, &requirements);
	memory_type = vk_find_memory_type(requirements.memoryTypeBits, properties);
	if (memory_type==UINT32_MAX)
	{
		fprintf_rl(stderr, "No Vulkan memory type supports buffer properties 0x%x\n", properties);
		vk_destroy_buffer(buffer);
		return VK_ERROR_FEATURE_NOT_PRESENT;
	}

	// Allocate and bind the selected memory type
	VkMemoryAllocateInfo allocation_info = { .sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize=requirements.size, .memoryTypeIndex=memory_type };
	ret = vkAllocateMemory(fb->vk.device, &allocation_info, NULL, &buffer->memory);
	if (ret != VK_SUCCESS)
	{
		vk_destroy_buffer(buffer);
		return ret;
	}
	ret = vkBindBufferMemory(fb->vk.device, buffer->buffer, buffer->memory, 0);
	if (ret != VK_SUCCESS)
	{
		vk_destroy_buffer(buffer);
		return ret;
	}
	buffer->capacity = MAXN(size, 4);

	// Persistently map upload and queue buffers requested by the caller
	if (map)
	{
		ret = vkMapMemory(fb->vk.device, buffer->memory, 0, VK_WHOLE_SIZE, 0, &buffer->mapped);
		if (ret != VK_SUCCESS)
		{
			vk_destroy_buffer(buffer);
			return ret;
		}
	}

	return VK_SUCCESS;
}

static VkResult vk_ensure_host_buffer(vk_buffer_t *buffer, VkDeviceSize required, VkBufferUsageFlags usage)
{
	VkDeviceSize capacity=4096;

	// Keep a reusable mapped allocation when it already fits this frame
	if (buffer->capacity >= MAXN(required, 4))
		return VK_SUCCESS;
	while (capacity < required)
		capacity <<= 1;
	vk_destroy_buffer(buffer);
	return vk_create_buffer(buffer, capacity, usage, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1);
}

static int vk_has_extension(VkPhysicalDevice device, const char *name)
{
	uint32_t extension_count=0;
	VkExtensionProperties *extensions;
	int found=0;

	// Inspect instance extensions when no physical device is supplied
	VkResult ret = device ? vkEnumerateDeviceExtensionProperties(device, NULL, &extension_count, NULL) :
		vkEnumerateInstanceExtensionProperties(NULL, &extension_count, NULL);
	if (ret!=VK_SUCCESS || extension_count==0)
		return 0;
	extensions = calloc(extension_count, sizeof(*extensions));
	if (!extensions)
		return 0;

	// Enable optional capabilities only after a complete successful enumeration
	ret = device ? vkEnumerateDeviceExtensionProperties(device, NULL, &extension_count, extensions) :
		vkEnumerateInstanceExtensionProperties(NULL, &extension_count, extensions);
	if (ret==VK_SUCCESS)
		for (uint32_t i=0; i < extension_count; i++)
			if (strcmp(extensions[i].extensionName, name)==0)
				found=1;
	free(extensions);
	return found;
}

int vk_probe()
{
	static int result = -1;
	VkInstance instance;
	uint32_t device_count=0;

	// Once: whether a Vulkan driver gives an instance and a GPU that can present, before any window exists, so that a device
	// without a driver (vkCreateInstance() then fails) starts in another mode rather than recreating its window
	if (result >= 0)
		return result;
	result = 0;
	VkApplicationInfo application_info = { .sType=VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName="rouziclib", .apiVersion=VK_API_VERSION_1_0 };
	VkInstanceCreateInfo instance_info = { .sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo=&application_info };
	if (vkCreateInstance(&instance_info, NULL, &instance) != VK_SUCCESS)
		return result;

	// A GPU with the swapchain extension
	if (vkEnumeratePhysicalDevices(instance, &device_count, NULL) == VK_SUCCESS && device_count)
	{
		VkPhysicalDevice *devices = calloc(device_count, sizeof(*devices));
		if (devices && vkEnumeratePhysicalDevices(instance, &device_count, devices) == VK_SUCCESS)
			for (uint32_t i=0; i < device_count && result==0; i++)
				result = vk_has_extension(devices[i], VK_KHR_SWAPCHAIN_EXTENSION_NAME);
		free(devices);
	}
	vkDestroyInstance(instance, NULL);
	return result;
}

static int vk_find_device_queue(VkPhysicalDevice device, uint32_t *queue_family, uint32_t *timestamp_valid_bits)
{
	uint32_t family_count=0;
	VkQueueFamilyProperties *families;
	int found=0;

	// Find one queue family that can compute, blit, and present
	vkGetPhysicalDeviceQueueFamilyProperties(device, &family_count, NULL);
	families = calloc(family_count, sizeof(*families));
	vkGetPhysicalDeviceQueueFamilyProperties(device, &family_count, families);
	for (uint32_t i=0; i < family_count && !found; i++)
	{
		VkBool32 present=VK_FALSE;
		VkQueueFlags required=VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
		vkGetPhysicalDeviceSurfaceSupportKHR(device, i, fb->vk.surface, &present);
		if ((families[i].queueFlags & required)==required && present)
		{
			*queue_family=i;
			// Return the timestamp width belonging to the selected queue
			*timestamp_valid_bits=families[i].timestampValidBits;
			found=1;
		}
	}
	free(families);
	return found;
}

#ifdef _WIN32
// Use constants omitted by rouziclib's NOWINOFFSETS Windows-header configuration
enum { RL_WS_CHILD=0x40000000L, RL_WS_DISABLED=0x08000000L, RL_WS_CLIPSIBLINGS=0x04000000L, RL_SW_HIDE=0, RL_SW_SHOWNOACTIVATE=4 };

static void vk_resize_surface_window()
{
	RECT client_rect;
	HWND parent_window;

	// Match the Vulkan child surface to the SDL client area
	if (!fb->vk.surface_window)
		return;
	parent_window=sdl_get_window_hwnd(fb->window);
	if (!GetClientRect(parent_window, &client_rect))
		return;
	SetWindowPos(fb->vk.surface_window, HWND_TOP, 0, 0, client_rect.right-client_rect.left, client_rect.bottom-client_rect.top, SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

static VkResult vk_create_surface_window()
{
	static int class_registered=0;
	static const wchar_t class_name[]=L"rouziclib_vulkan_surface";
	HWND parent_window;
	RECT client_rect;

	// Register one black non-input window class for Vulkan presentation
	if (!class_registered)
	{
		WNDCLASSEXW window_class = { .cbSize=sizeof(window_class), .lpfnWndProc=DefWindowProcW, .hInstance=GetModuleHandleW(NULL), .hCursor=LoadCursor(NULL, IDC_ARROW), .hbrBackground=(HBRUSH) GetStockObject(BLACK_BRUSH), .lpszClassName=class_name };
		if (!RegisterClassExW(&window_class) && GetLastError()!=ERROR_CLASS_ALREADY_EXISTS)
		{
			fprintf_rl(stderr, "RegisterClassExW for Vulkan surface failed (err %lu)\n", GetLastError());
			return VK_ERROR_INITIALIZATION_FAILED;
		}
		class_registered=1;
	}

	// Use a disabled child so mouse input reaches the SDL parent window
	parent_window=sdl_get_window_hwnd(fb->window);
	if (!GetClientRect(parent_window, &client_rect))
		return VK_ERROR_INITIALIZATION_FAILED;
	fb->vk.surface_window=CreateWindowExW(0, class_name, L"", RL_WS_CHILD | RL_WS_DISABLED | RL_WS_CLIPSIBLINGS, 0, 0, client_rect.right-client_rect.left, client_rect.bottom-client_rect.top, parent_window, NULL, GetModuleHandleW(NULL), NULL);
	if (!fb->vk.surface_window)
	{
		fprintf_rl(stderr, "CreateWindowExW for Vulkan surface failed (err %lu)\n", GetLastError());
		return VK_ERROR_INITIALIZATION_FAILED;
	}
	return VK_SUCCESS;
}

static void vk_show_surface_window()
{
	// Reveal Vulkan only after its replacement frame has been presented
	if (fb->vk.surface_window && !IsWindowVisible(fb->vk.surface_window))
		ShowWindow(fb->vk.surface_window, RL_SW_SHOWNOACTIVATE);
}
#endif

void vk_hide_surface_window()
{
	#ifdef _WIN32
	// Reveal the already-presented parent framebuffer without exposing an empty transition
	if (fb->vk.surface_window && IsWindowVisible(fb->vk.surface_window))
		ShowWindow(fb->vk.surface_window, RL_SW_HIDE);
	#endif
}

static VkResult vk_create_instance_surface()
{
	VkResult ret;
	unsigned extension_count=0;
	const char **extensions;
	#ifdef _WIN32
	const char *win32_extensions[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME,
		VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME };

	// Negotiate the instance dependencies for optional fullscreen-exclusive control
	int fullscreen_control = vk_has_extension(VK_NULL_HANDLE, VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME) &&
		vk_has_extension(VK_NULL_HANDLE, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
	extension_count = fullscreen_control ? 4 : 2;
	extensions = win32_extensions;
	#elif RL_SDL == 3
	// Ask SDL 3 for the platform surface extensions, copying its own array so it is released like the SDL 2 one
	Uint32 sdl_extension_count = 0;
	const char * const *sdl_extensions = SDL_Vulkan_GetInstanceExtensions(&sdl_extension_count);
	if (sdl_extensions == NULL)
	{
		fprintf_rl(stderr, "SDL_Vulkan_GetInstanceExtensions failed: %s\n", SDL_GetError());
		return VK_ERROR_EXTENSION_NOT_PRESENT;
	}
	extension_count = sdl_extension_count;
	extensions = calloc(extension_count + 1, sizeof(*extensions));
	memcpy(extensions, sdl_extensions, extension_count * sizeof(*extensions));
	#else
	// Ask SDL for the platform surface extensions required by this window
	if (!SDL_Vulkan_GetInstanceExtensions(fb->window, &extension_count, NULL))
	{
		fprintf_rl(stderr, "SDL_Vulkan_GetInstanceExtensions failed: %s\n", SDL_GetError());
		return VK_ERROR_EXTENSION_NOT_PRESENT;
	}
	extensions = calloc(extension_count, sizeof(*extensions));
	if (!SDL_Vulkan_GetInstanceExtensions(fb->window, &extension_count, extensions))
	{
		fprintf_rl(stderr, "SDL_Vulkan_GetInstanceExtensions failed: %s\n", SDL_GetError());
		free(extensions);
		return VK_ERROR_EXTENSION_NOT_PRESENT;
	}
	#endif

	// Create a Vulkan 1.0 instance without requiring optional validation layers
	VkApplicationInfo application_info = { .sType=VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName="rouziclib", .apiVersion=VK_API_VERSION_1_0 };
	VkInstanceCreateInfo instance_info = { .sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo=&application_info, .enabledExtensionCount=extension_count, .ppEnabledExtensionNames=extensions };

	ret = vkCreateInstance(&instance_info, NULL, &fb->vk.instance);
	#ifndef _WIN32
	free(extensions);
	#endif
	VK_ERR_RET("vkCreateInstance", ret);

	return vk_create_surface();
}

static VkResult vk_create_surface()
{
	#ifdef _WIN32
	// Create the Vulkan surface directly from the persistent SDL window handle
	VkWin32SurfaceCreateInfoKHR surface_info = { .sType=VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR, .hinstance=GetModuleHandle(NULL), .hwnd=fb->vk.surface_window };
	VkResult ret = vkCreateWin32SurfaceKHR(fb->vk.instance, &surface_info, NULL, &fb->vk.surface);
	VK_ERR_RET("vkCreateWin32SurfaceKHR", ret);
	#else
	// Create the SDL surface before choosing a presentation-capable device
	#if RL_SDL == 3
	if (!SDL_Vulkan_CreateSurface(fb->window, fb->vk.instance, NULL, &fb->vk.surface))
	#else
	if (!SDL_Vulkan_CreateSurface(fb->window, fb->vk.instance, &fb->vk.surface))
	#endif
	{
		fprintf_rl(stderr, "SDL_Vulkan_CreateSurface failed: %s\n", SDL_GetError());
		return VK_ERROR_SURFACE_LOST_KHR;
	}
	#endif

	return VK_SUCCESS;
}
static VkResult vk_select_device()
{
	VkResult ret;
	uint32_t device_count=0;
	VkPhysicalDevice *devices;
	int best_score=-1;

	// Enumerate devices and score only complete compute and presentation candidates
	ret = vkEnumeratePhysicalDevices(fb->vk.instance, &device_count, NULL);
	VK_ERR_RET("vkEnumeratePhysicalDevices", ret);
	if (device_count==0)
		return VK_ERROR_INCOMPATIBLE_DRIVER;
	devices = calloc(device_count, sizeof(*devices));
	vkEnumeratePhysicalDevices(fb->vk.instance, &device_count, devices);
	for (uint32_t i=0; i < device_count; i++)
	{
		uint32_t queue_family;
		uint32_t timestamp_valid_bits;
		VkPhysicalDeviceProperties properties;
		if (!vk_has_extension(devices[i], VK_KHR_SWAPCHAIN_EXTENSION_NAME) || !vk_find_device_queue(devices[i], &queue_family, &timestamp_valid_bits))
			continue;
		vkGetPhysicalDeviceProperties(devices[i], &properties);
		int score = properties.deviceType==VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 1000 : 0;
		score += (int) properties.limits.maxImageDimension2D;
		if (score > best_score)
		{
			best_score=score;
			fb->vk.gpu=devices[i];
			fb->vk.queue_family=queue_family;
			fb->vk.timestamp_valid_bits=timestamp_valid_bits;
			fb->vk.timestamp_period=properties.limits.timestampPeriod;
			fb->vk.unified_memory=properties.deviceType==VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU || properties.deviceType==VK_PHYSICAL_DEVICE_TYPE_CPU;
		}
	}
	free(devices);
	if (!fb->vk.gpu)
		return VK_ERROR_FEATURE_NOT_PRESENT;

	// Create one ordered queue shared by compute, transfers, and presentation
	float priority=1.f;
	const char *extensions[3] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
	uint32_t extension_count=1;
	#ifdef RL_VK_DISPLAY_TIMING
	// The presentation timing extension when the device has it
	fb->vk.display_timing = vk_has_extension(fb->vk.gpu, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME);
	if (fb->vk.display_timing)
		extensions[extension_count++] = VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME;
	#endif
	#ifdef _WIN32
	// Disallow driver-managed exclusive scanout when all extension dependencies are supported
	int fullscreen_control = vkGetInstanceProcAddr(fb->vk.instance, "vkGetPhysicalDeviceProperties2KHR") &&
		vkGetInstanceProcAddr(fb->vk.instance, "vkGetPhysicalDeviceSurfaceCapabilities2KHR") &&
		vk_has_extension(fb->vk.gpu, VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME);
	if (fullscreen_control)
		extensions[extension_count++] = VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME;
	#endif
	VkDeviceQueueCreateInfo queue_info = { .sType=VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex=fb->vk.queue_family, .queueCount=1, .pQueuePriorities=&priority };
	VkDeviceCreateInfo device_info = { .sType=VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount=1, .pQueueCreateInfos=&queue_info, .enabledExtensionCount=extension_count, .ppEnabledExtensionNames=extensions };
	ret = vkCreateDevice(fb->vk.gpu, &device_info, NULL, &fb->vk.device);
	VK_ERR_RET("vkCreateDevice", ret);
	vkGetDeviceQueue(fb->vk.device, fb->vk.queue_family, 0, &fb->vk.queue);

	// The presentation timing functions, without which it isn't used
	if (fb->vk.display_timing)
	{
		fb->vk.get_past_presentation_timing = (PFN_vkGetPastPresentationTimingGOOGLE) vkGetDeviceProcAddr(fb->vk.device, "vkGetPastPresentationTimingGOOGLE");
		fb->vk.get_refresh_cycle_duration = (PFN_vkGetRefreshCycleDurationGOOGLE) vkGetDeviceProcAddr(fb->vk.device, "vkGetRefreshCycleDurationGOOGLE");
		fb->vk.display_timing = fb->vk.get_past_presentation_timing && fb->vk.get_refresh_cycle_duration;
	}

	#ifdef _WIN32
	// Report the negotiated policy once so fullscreen diagnostics do not flood the host
	fprintf_rl(stdout, "Vulkan automatic fullscreen exclusive: %s\n",
		fullscreen_control ? "disabled" : "driver default (extension unavailable)");
	#endif

	// Allocate resettable command buffers from one family-owned pool
	VkCommandPoolCreateInfo pool_info = { .sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex=fb->vk.queue_family, .flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT };
	ret = vkCreateCommandPool(fb->vk.device, &pool_info, NULL, &fb->vk.command_pool);
	VK_ERR_RET("vkCreateCommandPool", ret);

	return VK_SUCCESS;
}

static void vk_destroy_image_views(VkImageView *views, uint32_t count)
{
	// Destroy and free an array of image views, some of which may not have been created
	if (views==NULL)
		return;
	for (uint32_t i=0; i < count; i++)
		if (views[i])
			vkDestroyImageView(fb->vk.device, views[i], NULL);
	free(views);
}

static void vk_destroy_swapchain()
{
	// Release the presentation semaphores once their swapchain is idle
	for (uint32_t i=0; i < fb->vk.swapchain_image_count; i++)
		if (fb->vk.swapchain_render_finished[i])
			vkDestroySemaphore(fb->vk.device, fb->vk.swapchain_render_finished[i], NULL);
	free_null(&fb->vk.swapchain_render_finished);

	// Release the views of directly written swapchain images
	vk_destroy_image_views(fb->vk.swapchain_views, fb->vk.swapchain_image_count);
	fb->vk.swapchain_views=NULL;
	fb->vk.swapchain_storage=0;

	// Release swapchain images before destroying the presentation chain
	free_null(&fb->vk.swapchain_images);
	if (fb->vk.swapchain)
		vkDestroySwapchainKHR(fb->vk.device, fb->vk.swapchain, NULL);
	fb->vk.swapchain=VK_NULL_HANDLE;
	fb->vk.swapchain_image_count=0;
}

static VkResult vk_recreate_surface()
{
	// Drop the chain and the surface of the destroyed native window, since a new chain can't retire one from another surface
	vkDeviceWaitIdle(fb->vk.device);
	vk_destroy_swapchain();
	if (fb->vk.surface)
		vkDestroySurfaceKHR(fb->vk.instance, fb->vk.surface, NULL);
	fb->vk.surface=VK_NULL_HANDLE;

	// Make a surface on the window's current native window, which fails while the app has none
	VkResult ret=vk_create_surface();
	if (ret!=VK_SUCCESS)
	{
		fb->vk.surface=VK_NULL_HANDLE;
		return ret;
	}
	vk_surface_lost=0;
	fb->vk.swapchain_dirty=1;
	return VK_SUCCESS;
}

static VkResult vk_create_swapchain()
{
	VkResult ret;
	VkSurfaceCapabilitiesKHR capabilities;
	uint32_t format_count=0;
	VkSurfaceFormatKHR *formats;
	VkSurfaceFormatKHR selected_format;
	VkCompositeAlphaFlagBitsKHR composite_alpha=VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
	VkSwapchainKHR old_swapchain=fb->vk.swapchain, new_swapchain=VK_NULL_HANDLE;
	VkImage *old_swapchain_images=fb->vk.swapchain_images;
	VkImageView *old_swapchain_views=fb->vk.swapchain_views;
	VkSemaphore *old_render_finished=fb->vk.swapchain_render_finished;
	uint32_t old_image_count=fb->vk.swapchain_image_count;
	int drawable_width=0, drawable_height=0;

	#ifdef _WIN32
	// Resize the Vulkan child before querying its presentation capabilities
	vk_resize_surface_window();
	#endif

	// Query the current surface and reject presentation paths without transfer destinations
	ret = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(fb->vk.gpu, fb->vk.surface, &capabilities);
	VK_ERR_RET("vkGetPhysicalDeviceSurfaceCapabilitiesKHR", ret);
	if (!(capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT))
		return VK_ERROR_FORMAT_NOT_SUPPORTED;
	vkGetPhysicalDeviceSurfaceFormatsKHR(fb->vk.gpu, fb->vk.surface, &format_count, NULL);
	if (format_count==0)
		return VK_ERROR_FORMAT_NOT_SUPPORTED;
	formats = calloc(format_count, sizeof(*formats));
	vkGetPhysicalDeviceSurfaceFormatsKHR(fb->vk.gpu, fb->vk.surface, &format_count, formats);
	selected_format=formats[0];
	// Choose a concrete preferred format when the surface reports no restriction
	if (format_count==1 && selected_format.format==VK_FORMAT_UNDEFINED)
	{
		selected_format.format=VK_FORMAT_B8G8R8A8_UNORM;
		selected_format.colorSpace=VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
	}
	for (uint32_t i=0; i < format_count; i++)
		if (formats[i].format==VK_FORMAT_R8G8B8A8_UNORM && formats[i].colorSpace==VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
		{
			selected_format=formats[i];
			break;
		}
	if (selected_format.format!=VK_FORMAT_R8G8B8A8_UNORM || selected_format.colorSpace!=VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
		for (uint32_t i=0; i < format_count; i++)
			if (formats[i].format==VK_FORMAT_B8G8R8A8_UNORM && formats[i].colorSpace==VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
			{
				selected_format=formats[i];
				break;
			}
	free(formats);

	// Read the drawable size with the API provided by each SDL version
	#if RL_SDL == 3
	SDL_GetWindowSizeInPixels(fb->window, &drawable_width, &drawable_height);
	#else
	SDL_Vulkan_GetDrawableSize(fb->window, &drawable_width, &drawable_height);
	#endif

	// With a pixel scale the framebuffer is the window's size divided by it, rounded up as in sdl_handle_window_resize(), and so is
	// the swapchain when the surface allows it, the compositor scaling its images up to the window smoothly. Otherwise, or for
	// pixelated upscaling (upscale_nearest), vk_drawq_run() blits the framebuffer up into images of the window's size, nearest-neighbour
	if (fb->pixel_scale > 1 && !fb->vk.upscale_nearest && drawable_width > 0 && drawable_height > 0)
	{
		drawable_width = MAXN(1, (int) ceil(drawable_width / fb->pixel_scale - 1e-9));
		drawable_height = MAXN(1, (int) ceil(drawable_height / fb->pixel_scale - 1e-9));
	}

	// The drawable size (divided by the pixel scale) when the surface allows it: right after a rotation Android still gives the surface's old size as its current
	// extent while allowing any size, and a swapchain of the old size would stay, the compositor stretching its images into the window,
	// which drops rows and columns. Otherwise the current extent, or the drawable size when the surface leaves it variable
	if (drawable_width > 0 && drawable_height > 0 &&
		(uint32_t) drawable_width >= capabilities.minImageExtent.width && (uint32_t) drawable_width <= capabilities.maxImageExtent.width &&
		(uint32_t) drawable_height >= capabilities.minImageExtent.height && (uint32_t) drawable_height <= capabilities.maxImageExtent.height)
	{
		fb->vk.swapchain_extent.width=drawable_width;
		fb->vk.swapchain_extent.height=drawable_height;
	}
	else if (capabilities.currentExtent.width != UINT32_MAX)
		fb->vk.swapchain_extent=capabilities.currentExtent;
	else
	{
		if (drawable_width<=0 || drawable_height<=0)
			return VK_NOT_READY;
		fb->vk.swapchain_extent.width=rangelimit(drawable_width, capabilities.minImageExtent.width, capabilities.maxImageExtent.width);
		fb->vk.swapchain_extent.height=rangelimit(drawable_height, capabilities.minImageExtent.height, capabilities.maxImageExtent.height);
	}
	if (fb->vk.swapchain_extent.width==0 || fb->vk.swapchain_extent.height==0)
		return VK_NOT_READY;

	// Present unrotated images in the window's orientation and let the compositor rotate them, since the drawing isn't pre-rotated
	VkSurfaceTransformFlagBitsKHR pre_transform=capabilities.currentTransform;
	vk_compositor_rotates=0;
	if ((capabilities.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) && pre_transform != VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
	{
		vk_compositor_rotates=1;
		pre_transform=VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
	}

	// Choose a supported opaque composite mode and FIFO presentation for guaranteed vsync
	if (!(capabilities.supportedCompositeAlpha & composite_alpha))
		for (uint32_t bit=0; bit < 4; bit++)
			if (capabilities.supportedCompositeAlpha & (1u << bit))
			{
				composite_alpha=(VkCompositeAlphaFlagBitsKHR) (1u << bit);
				break;
			}
	// As few images as the surface allows, so that as few frames as possible can wait for the display (each adding a refresh period
	// of delay), at least two for FIFO presentation
	uint32_t image_count=MAXN(2, capabilities.minImageCount);
	if (capabilities.maxImageCount && image_count > capabilities.maxImageCount)
		image_count=capabilities.maxImageCount;

	// On GPUs that share the CPU's memory, where a full-screen copy costs a lot of the memory bandwidth, let the compute shader
	// write RGBA swapchain images directly when they can be storage images
	VkFormatProperties format_properties;
	vkGetPhysicalDeviceFormatProperties(fb->vk.gpu, selected_format.format, &format_properties);
	int storage = fb->vk.unified_memory && selected_format.format==VK_FORMAT_R8G8B8A8_UNORM && (capabilities.supportedUsageFlags & VK_IMAGE_USAGE_STORAGE_BIT) && (format_properties.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT);

	// Retire the previous chain only after its replacement has been created
	VkSwapchainCreateInfoKHR swapchain_info = { .sType=VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface=fb->vk.surface, .minImageCount=image_count, .imageFormat=selected_format.format, .imageColorSpace=selected_format.colorSpace, .imageExtent=fb->vk.swapchain_extent, .imageArrayLayers=1, .imageUsage=VK_IMAGE_USAGE_TRANSFER_DST_BIT | (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0), .imageSharingMode=VK_SHARING_MODE_EXCLUSIVE, .preTransform=pre_transform, .compositeAlpha=composite_alpha, .presentMode=VK_PRESENT_MODE_FIFO_KHR, .clipped=VK_TRUE, .oldSwapchain=old_swapchain };
	#ifdef _WIN32
	// Keep borderless fullscreen from implicitly retaining exclusive ownership after Alt+Tab
	VkSurfaceFullScreenExclusiveInfoEXT fullscreen_info = { .sType=VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT,
		.fullScreenExclusive=VK_FULL_SCREEN_EXCLUSIVE_DISALLOWED_EXT };
	if (vkGetDeviceProcAddr(fb->vk.device, "vkAcquireFullScreenExclusiveModeEXT"))
		swapchain_info.pNext = &fullscreen_info;
	#endif
	ret = vkCreateSwapchainKHR(fb->vk.device, &swapchain_info, NULL, &new_swapchain);
	VK_ERR_RET("vkCreateSwapchainKHR", ret);
	fb->vk.swapchain=new_swapchain;
	fb->vk.swapchain_images=NULL;
	fb->vk.swapchain_views=NULL;
	fb->vk.swapchain_storage=0;
	fb->vk.swapchain_render_finished=NULL;
	fb->vk.swapchain_image_count=0;
	// Release synchronization and views belonging to the retired presentation images
	for (uint32_t i=0; i < old_image_count; i++)
		if (old_render_finished[i])
			vkDestroySemaphore(fb->vk.device, old_render_finished[i], NULL);
	free(old_render_finished);
	vk_destroy_image_views(old_swapchain_views, old_image_count);
	free(old_swapchain_images);
	if (old_swapchain)
		vkDestroySwapchainKHR(fb->vk.device, old_swapchain, NULL);
	fb->vk.swapchain_format=selected_format.format;
	vkGetSwapchainImagesKHR(fb->vk.device, fb->vk.swapchain, &fb->vk.swapchain_image_count, NULL);
	fb->vk.swapchain_images=calloc(fb->vk.swapchain_image_count, sizeof(*fb->vk.swapchain_images));
	vkGetSwapchainImagesKHR(fb->vk.device, fb->vk.swapchain, &fb->vk.swapchain_image_count, fb->vk.swapchain_images);

	// Give each image a view for the compute shader when it writes them directly, falling back to copies if one can't be made
	if (storage)
	{
		fb->vk.swapchain_views=calloc(fb->vk.swapchain_image_count, sizeof(*fb->vk.swapchain_views));
		fb->vk.swapchain_storage=1;
		for (uint32_t i=0; i < fb->vk.swapchain_image_count; i++)
		{
			VkImageViewCreateInfo view_info = { .sType=VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image=fb->vk.swapchain_images[i], .viewType=VK_IMAGE_VIEW_TYPE_2D, .format=selected_format.format, .subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1} };
			if (vkCreateImageView(fb->vk.device, &view_info, NULL, &fb->vk.swapchain_views[i]) != VK_SUCCESS)
			{
				fb->vk.swapchain_views[i]=VK_NULL_HANDLE;
				fb->vk.swapchain_storage=0;
			}
		}
	}

	// Give each swapchain image a semaphore reusable only after that image is acquired again
	fb->vk.swapchain_render_finished=calloc(fb->vk.swapchain_image_count, sizeof(*fb->vk.swapchain_render_finished));
	VkSemaphoreCreateInfo semaphore_info = { .sType=VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
	for (uint32_t i=0; i < fb->vk.swapchain_image_count; i++)
	{
		ret=vkCreateSemaphore(fb->vk.device, &semaphore_info, NULL, &fb->vk.swapchain_render_finished[i]);
		VK_ERR_RET("vkCreateSemaphore", ret);
	}
	fb->vk.swapchain_dirty=0;

	// A new chain's frames are counted from the start again, the refresh period asked for at the next present
	fb->vk.present_id = fb->vk.shown_id = 0;
	memset(fb->vk.queued_ns, 0, sizeof(fb->vk.queued_ns));
	fb->vk.refresh_ns = 0;
	fb->vk.refresh_check = 0;
	fprintf_rl(stdout, "Vulkan swapchain: %ux%u, %u images (surface minimum %u), presentation timing %s\n", fb->vk.swapchain_extent.width,
		fb->vk.swapchain_extent.height, fb->vk.swapchain_image_count, capabilities.minImageCount, fb->vk.display_timing ? "on" : "unavailable");

	return VK_SUCCESS;
}

static VkResult vk_create_output_image(vk_frame_t *frame)
{
	VkResult ret;
	VkMemoryRequirements requirements;
	uint32_t memory_type;

	// Create one compute output image for this independently reusable frame slot
	VkImageCreateInfo image_info = { .sType=VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType=VK_IMAGE_TYPE_2D, .format=VK_FORMAT_R8G8B8A8_UNORM, .extent={fb->maxdim.x, fb->maxdim.y, 1}, .mipLevels=1, .arrayLayers=1, .samples=VK_SAMPLE_COUNT_1_BIT, .tiling=VK_IMAGE_TILING_OPTIMAL, .usage=VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, .sharingMode=VK_SHARING_MODE_EXCLUSIVE, .initialLayout=VK_IMAGE_LAYOUT_UNDEFINED };
	ret = vkCreateImage(fb->vk.device, &image_info, NULL, &frame->output_image);
	VK_ERR_RET("vkCreateImage", ret);
	vkGetImageMemoryRequirements(fb->vk.device, frame->output_image, &requirements);
	memory_type=vk_find_memory_type(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	if (memory_type==UINT32_MAX)
		return VK_ERROR_FEATURE_NOT_PRESENT;

	// Allocate and bind device-local image memory
	VkMemoryAllocateInfo allocation_info = { .sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize=requirements.size, .memoryTypeIndex=memory_type };
	ret = vkAllocateMemory(fb->vk.device, &allocation_info, NULL, &frame->output_memory);
	VK_ERR_RET("vkAllocateMemory", ret);
	ret = vkBindImageMemory(fb->vk.device, frame->output_image, frame->output_memory, 0);
	VK_ERR_RET("vkBindImageMemory", ret);

	// Expose the image to the compute descriptor set
	VkImageViewCreateInfo view_info = { .sType=VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image=frame->output_image, .viewType=VK_IMAGE_VIEW_TYPE_2D, .format=VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1} };
	ret = vkCreateImageView(fb->vk.device, &view_info, NULL, &frame->output_view);
	VK_ERR_RET("vkCreateImageView", ret);

	return VK_SUCCESS;
}

static VkResult vk_create_pipeline()
{
	VkResult ret;
	VkShaderModule shader_module;
	VkDescriptorSetLayoutBinding bindings[6];
	VkSampler samplers[RL_VK_MAX_LAYERS];
	VkFormatProperties layer_properties;
	VkPhysicalDeviceProperties device_properties;

	// The layers' 16-bit linear RGBA textures, filtered by the sampler when the GPU can, otherwise no textures, the shader reading the
	// rasters from the resource buffer and filtering them itself
	vkGetPhysicalDeviceFormatProperties(fb->vk.gpu, VK_FORMAT_R16G16B16A16_UNORM, &layer_properties);
	vkGetPhysicalDeviceProperties(fb->vk.gpu, &device_properties);
	fb->vk.layers_supported = (layer_properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) && device_properties.limits.maxPushConstantsSize >= sizeof(vk_drawq_constants_t);
	fb->vk.layer_filter_manual = (layer_properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) == 0;
	fb->vk.max_image_dim = device_properties.limits.maxImageDimension2D;

	// The layers' sampler, linear unless the shader filters, a transparent black border outside them as the drawing queue's blits
	// take nothing from outside the image
	VkFilter layer_filter = fb->vk.layer_filter_manual ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
	VkSamplerCreateInfo sampler_info = { .sType=VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter=layer_filter, .minFilter=layer_filter, .mipmapMode=VK_SAMPLER_MIPMAP_MODE_NEAREST, .addressModeU=VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, .addressModeV=VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, .addressModeW=VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, .minLod=0.f, .maxLod=0.f, .borderColor=VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK, .unnormalizedCoordinates=VK_FALSE };
	ret = vkCreateSampler(fb->vk.device, &sampler_info, NULL, &fb->vk.layer_sampler);
	VK_ERR_RET("vkCreateSampler", ret);
	for (int i=0; i < RL_VK_MAX_LAYERS; i++)
		samplers[i] = fb->vk.layer_sampler;

	// Describe four storage buffers and one storage image used by the compute shader
	memset(bindings, 0, sizeof(bindings));
	for (uint32_t i=0; i < 4; i++)
	{
		bindings[i].binding=i;
		bindings[i].descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		bindings[i].descriptorCount=1;
		bindings[i].stageFlags=VK_SHADER_STAGE_COMPUTE_BIT;
	}
	bindings[4].binding=4;
	bindings[4].descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
	bindings[4].descriptorCount=1;
	bindings[4].stageFlags=VK_SHADER_STAGE_COMPUTE_BIT;
	bindings[5].binding=5;
	bindings[5].descriptorType=VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	bindings[5].descriptorCount=RL_VK_MAX_LAYERS;
	bindings[5].stageFlags=VK_SHADER_STAGE_COMPUTE_BIT;
	bindings[5].pImmutableSamplers=samplers;
	VkDescriptorSetLayoutCreateInfo layout_info = { .sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount=6, .pBindings=bindings };
	ret = vkCreateDescriptorSetLayout(fb->vk.device, &layout_info, NULL, &fb->vk.descriptor_layout);
	VK_ERR_RET("vkCreateDescriptorSetLayout", ret);

	// Create the pipeline layout with compact per-frame dimensions and seed constants
	VkPushConstantRange push_range = { .stageFlags=VK_SHADER_STAGE_COMPUTE_BIT, .offset=0, .size=sizeof(vk_drawq_constants_t) };
	VkPipelineLayoutCreateInfo pipeline_layout_info = { .sType=VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount=1, .pSetLayouts=&fb->vk.descriptor_layout, .pushConstantRangeCount=1, .pPushConstantRanges=&push_range };
	ret = vkCreatePipelineLayout(fb->vk.device, &pipeline_layout_info, NULL, &fb->vk.pipeline_layout);
	VK_ERR_RET("vkCreatePipelineLayout", ret);

	// Load the validated embedded SPIR-V and create the compute pipeline
	VkShaderModuleCreateInfo shader_info = { .sType=VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize=vk_drawqueue_comp_spv_size, .pCode=vk_drawqueue_comp_spv };
	ret = vkCreateShaderModule(fb->vk.device, &shader_info, NULL, &shader_module);
	VK_ERR_RET("vkCreateShaderModule", ret);
	VkPipelineShaderStageCreateInfo stage_info = { .sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage=VK_SHADER_STAGE_COMPUTE_BIT, .module=shader_module, .pName="main" };
	VkComputePipelineCreateInfo pipeline_info = { .sType=VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .stage=stage_info, .layout=fb->vk.pipeline_layout };
	ret = vkCreateComputePipelines(fb->vk.device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &fb->vk.compute_pipeline);
	vkDestroyShaderModule(fb->vk.device, shader_module, NULL);
	VK_ERR_RET("vkCreateComputePipelines", ret);

	// Allocate enough descriptors for every in-flight output image
	VkDescriptorPoolSize pool_sizes[3] = {
		{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4*RL_VK_FRAMES_IN_FLIGHT },
		{ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, RL_VK_FRAMES_IN_FLIGHT },
		{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, RL_VK_MAX_LAYERS*RL_VK_FRAMES_IN_FLIGHT }
	};
	VkDescriptorPoolCreateInfo pool_info = { .sType=VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets=RL_VK_FRAMES_IN_FLIGHT, .poolSizeCount=3, .pPoolSizes=pool_sizes };
	ret = vkCreateDescriptorPool(fb->vk.device, &pool_info, NULL, &fb->vk.descriptor_pool);
	VK_ERR_RET("vkCreateDescriptorPool", ret);

	return VK_SUCCESS;
}

static void vk_destroy_layer_image(vk_layer_image_t *li)
{
	// Release a layer's texture (no frame uses it once the frame's fence has passed)
	if (li->view)
		vkDestroyImageView(fb->vk.device, li->view, NULL);
	if (li->image)
		vkDestroyImage(fb->vk.device, li->image, NULL);
	if (li->memory)
		vkFreeMemory(fb->vk.device, li->memory, NULL);
	memset(li, 0, sizeof(*li));
}

static VkResult vk_create_layer_image(vk_layer_image_t *li, int32_t w, int32_t h, VkFormat format)
{
	VkResult ret;
	VkMemoryRequirements requirements;
	uint32_t memory_type;

	// A texture that copies of a raster's uploaded rows go into and that the compute shader samples
	memset(li, 0, sizeof(*li));
	VkImageCreateInfo image_info = { .sType=VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType=VK_IMAGE_TYPE_2D, .format=format, .extent={w, h, 1}, .mipLevels=1, .arrayLayers=1, .samples=VK_SAMPLE_COUNT_1_BIT, .tiling=VK_IMAGE_TILING_OPTIMAL, .usage=VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, .sharingMode=VK_SHARING_MODE_EXCLUSIVE, .initialLayout=VK_IMAGE_LAYOUT_UNDEFINED };
	ret = vkCreateImage(fb->vk.device, &image_info, NULL, &li->image);
	VK_ERR_RET("vkCreateImage (layer)", ret);
	vkGetImageMemoryRequirements(fb->vk.device, li->image, &requirements);
	memory_type=vk_find_memory_type(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	if (memory_type==UINT32_MAX)
	{
		vk_destroy_layer_image(li);
		return VK_ERROR_FEATURE_NOT_PRESENT;
	}
	VkMemoryAllocateInfo allocation_info = { .sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize=requirements.size, .memoryTypeIndex=memory_type };
	ret = vkAllocateMemory(fb->vk.device, &allocation_info, NULL, &li->memory);
	VK_ERR_RET("vkAllocateMemory (layer)", ret);
	ret = vkBindImageMemory(fb->vk.device, li->image, li->memory, 0);
	VK_ERR_RET("vkBindImageMemory (layer)", ret);
	VkImageViewCreateInfo view_info = { .sType=VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image=li->image, .viewType=VK_IMAGE_VIEW_TYPE_2D, .format=format, .subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1} };
	ret = vkCreateImageView(fb->vk.device, &view_info, NULL, &li->view);
	VK_ERR_RET("vkCreateImageView (layer)", ret);
	li->w = w;
	li->h = h;
	li->layout = VK_IMAGE_LAYOUT_UNDEFINED;
	return VK_SUCCESS;
}

static VkResult vk_layers_prepare()
{
	VkResult ret;

	// The empty texture for the bindings no layer uses, 8-bit as every GPU samples those
	if (fb->vk.empty_image.image == VK_NULL_HANDLE)
	{
		ret = vk_create_layer_image(&fb->vk.empty_image, 1, 1, VK_FORMAT_R8G8B8A8_UNORM);
		VK_ERR_RET("vk_create_layer_image (empty)", ret);
	}

	// Each layer's texture at its raster's size, made again when the size changes, none when the shader reads the rasters from the buffer
	for (int i=0; i < fb->vk.layer_count && fb->vk.layer_filter_manual==0; i++)
	{
		vk_layer_t *l = &fb->vk.layer[i];
		vk_layer_image_t *li = &fb->vk.layer_image[i];
		if (li->image && li->w == l->w && li->h == l->h)
			continue;
		vk_destroy_layer_image(li);
		ret = vk_create_layer_image(li, l->w, l->h, VK_FORMAT_R16G16B16A16_UNORM);
		if (ret != VK_SUCCESS)
		{
			// The layers aren't composited from textures any more, the window module blitting them again from the next frame
			fb->vk.layer_count = 0;
			fb->vk.layers_supported = 0;
			return ret;
		}
	}
	return VK_SUCCESS;
}

static void vk_layers_record(VkCommandBuffer command_buffer)
{
	// The empty texture cleared once, its layout then being the one the shader reads it in
	vk_layer_image_t *ei = &fb->vk.empty_image;
	if (ei->layout == VK_IMAGE_LAYOUT_UNDEFINED)
	{
		VkClearColorValue zero = {{0.f, 0.f, 0.f, 0.f}};
		VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
		VkImageMemoryBarrier to_dst = { .sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask=0, .dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout=VK_IMAGE_LAYOUT_UNDEFINED, .newLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .image=ei->image, .subresourceRange=range };
		vkCmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &to_dst);
		vkCmdClearColorImage(command_buffer, ei->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
		VkImageMemoryBarrier to_read = { .sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask=VK_ACCESS_SHADER_READ_BIT, .oldLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .newLayout=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .image=ei->image, .subresourceRange=range };
		vkCmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &to_read);
		ei->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	}

	// Each layer's changed rows copied from the resource buffer into its texture on the GPU, the whole raster when its texture is
	// new or the raster moved in the buffer (or the buffer was made again), nothing when it didn't change or has no texture
	for (int i=0; i < fb->vk.layer_count && fb->vk.layer_filter_manual==0; i++)
	{
		vk_layer_t *l = &fb->vk.layer[i];
		vk_layer_image_t *li = &fb->vk.layer_image[i];
		int whole = li->layout == VK_IMAGE_LAYOUT_UNDEFINED || li->copied_buffer != fb->vk.resource_data.buffer || li->copied_offset != l->offset;
		int32_t y0 = whole ? 0 : MAXN(0, l->y0), y1 = whole ? l->h : MINN(l->h, l->y1);
		if (y1 <= y0)
			continue;

		// The texture made writable after earlier frames' reads, and the buffer's rows readable after their upload (by the host into a
		// mapped buffer or by a copy from staging)
		VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
		VkImageMemoryBarrier to_dst = { .sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask=whole ? 0 : VK_ACCESS_SHADER_READ_BIT, .dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout=whole ? VK_IMAGE_LAYOUT_UNDEFINED : li->layout, .newLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .image=li->image, .subresourceRange=range };
		VkBufferMemoryBarrier rows_ready = { .sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, .srcAccessMask=VK_ACCESS_HOST_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT, .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .buffer=fb->vk.resource_data.buffer, .offset=0, .size=VK_WHOLE_SIZE };
		vkCmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 1, &rows_ready, 1, &to_dst);

		// The rows, 8 bytes per pixel (RGBA 1.15, read as 16-bit unsigned normalised values that the shader scales back)
		VkBufferImageCopy copy = { .bufferOffset=l->offset + (VkDeviceSize) y0 * l->w * 8, .bufferRowLength=l->w, .bufferImageHeight=0, .imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageOffset={0, y0, 0}, .imageExtent={l->w, y1-y0, 1} };
		vkCmdCopyBufferToImage(command_buffer, fb->vk.resource_data.buffer, li->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);

		// Then readable by the shader
		VkImageMemoryBarrier to_read = { .sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask=VK_ACCESS_SHADER_READ_BIT, .oldLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .newLayout=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .image=li->image, .subresourceRange=range };
		vkCmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &to_read);
		li->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		li->copied_buffer = fb->vk.resource_data.buffer;
		li->copied_offset = l->offset;
	}
}

int vk_layers_available()
{
	// Layers can be composited by the shader when Vulkan draws and the GPU samples 16-bit linear RGBA textures (or the shader reads
	// the rasters from the resource buffer when it can't filter them)
	return fb->use_drawq==DRAWQ_MODE_VULKAN && fb->vk.initialised && fb->vk.layers_supported;
}

int vk_layer_fits(raster_t *r, rect_t rect)
{
	xy_t pscale, pos;

	// A linear 1.15 raster (lrgb, with or without alpha or transmittance) shown at any positive scale, magnified by texture
	// filtering (bilinear, or antialiased nearest), or by the shader's flat-top filter like the drawing queue's blits
	if (r->l==NULL || r->srgb || r->f || r->sq || r->buf || r->dim.x < 1 || r->dim.y < 1 ||
		(uint32_t) r->dim.x > fb->vk.max_image_dim || (uint32_t) r->dim.y > fb->vk.max_image_dim)
		return 0;

	// Without textures the size goes to the shader in 13 bits each
	if (fb->vk.layer_filter_manual && (r->dim.x > 8191 || r->dim.y > 8191))
		return 0;
	rect_range_and_dim_to_scale_offset(rect, r->dim, &pscale, &pos, 0);
	return pscale.x > 0. && pscale.y > 0.;
}

void vk_layer_add(raster_t *r, rect_t rect, int interp, int blended_over, int changed_y0, int changed_y1)
{
	xy_t pscale, pos;

	// Layers composited from textures at the start of the shader, in the order added, under what the drawing queue draws, mapped
	// like blit_in_rect() with keep_aspect_ratio off maps them (rect in framebuffer pixels), which vk_layer_fits() must allow
	if (fb->vk.layer_count >= RL_VK_MAX_LAYERS)
		return;
	vk_layer_t *l = &fb->vk.layer[fb->vk.layer_count++];
	rect_range_and_dim_to_scale_offset(rect, r->dim, &pscale, &pos, 0);
	l->offset = cl_add_raster_to_data_table(r);
	l->w = r->dim.x;
	l->h = r->dim.y;
	l->y0 = MAXN(0, changed_y0);
	l->y1 = MINN(r->dim.y, changed_y1);
	l->map[0] = 1. / pscale.x;
	l->map[1] = 1. / pscale.y;
	l->map[2] = pos.x;
	l->map[3] = pos.y;

	// Antialiased nearest when magnified (as blit_in_rect() does it) or the flat-top filter, the alpha as blit_dq_fmt() reads it,
	// added or blended over the layers below, read from the resource buffer and filtered by the shader when the sampler can't filter
	l->flags = (interp==AA_NEAREST_INTERP && pscale.x >= 1. && pscale.y >= 1. ? 1 : 0) | ((r->alpha_premul ? (r->transmittance ? 2 : 1) : 0) << 1) | (blended_over ? 8 : 0) | (fb->vk.layer_filter_manual ? 16 | (uint32_t) l->w << 6 | (uint32_t) l->h << 19 : 0);
}

static VkResult vk_create_frames()
{
	VkResult ret;
	VkCommandBuffer command_buffers[RL_VK_FRAMES_IN_FLIGHT];
	VkDescriptorSetLayout layouts[RL_VK_FRAMES_IN_FLIGHT];
	VkDescriptorSet descriptor_sets[RL_VK_FRAMES_IN_FLIGHT];

	// Allocate one primary command buffer for each reusable frame slot
	VkCommandBufferAllocateInfo command_info = { .sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool=fb->vk.command_pool, .level=VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount=RL_VK_FRAMES_IN_FLIGHT };
	ret = vkAllocateCommandBuffers(fb->vk.device, &command_info, command_buffers);
	VK_ERR_RET("vkAllocateCommandBuffers", ret);

	// Allocate one descriptor set per output image
	for (int i=0; i < RL_VK_FRAMES_IN_FLIGHT; i++)
		layouts[i]=fb->vk.descriptor_layout;
	VkDescriptorSetAllocateInfo descriptor_info = { .sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool=fb->vk.descriptor_pool, .descriptorSetCount=RL_VK_FRAMES_IN_FLIGHT, .pSetLayouts=layouts };
	ret = vkAllocateDescriptorSets(fb->vk.device, &descriptor_info, descriptor_sets);
	VK_ERR_RET("vkAllocateDescriptorSets", ret);

	for (int i=0; i < RL_VK_FRAMES_IN_FLIGHT; i++)
	{
		vk_frame_t *frame=&fb->vk.frame[i];
		frame->command_buffer=command_buffers[i];
		frame->descriptor_set=descriptor_sets[i];

		// Create a signalled fence and acquisition semaphore for this reusable frame slot
		VkFenceCreateInfo fence_info = { .sType=VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags=VK_FENCE_CREATE_SIGNALED_BIT };
		VkSemaphoreCreateInfo semaphore_info = { .sType=VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
		ret = vkCreateFence(fb->vk.device, &fence_info, NULL, &frame->fence);
		VK_ERR_RET("vkCreateFence", ret);

		ret = vkCreateSemaphore(fb->vk.device, &semaphore_info, NULL, &frame->image_available);
		VK_ERR_RET("vkCreateSemaphore", ret);
		// Create timestamp queries for GPU work profiling
		if (fb->vk.timestamp_valid_bits)
		{
			VkQueryPoolCreateInfo query_info = { .sType=VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType=VK_QUERY_TYPE_TIMESTAMP, .queryCount=2 };
			ret = vkCreateQueryPool(fb->vk.device, &query_info, NULL, &frame->timestamp_pool);
			VK_ERR_RET("vkCreateQueryPool", ret);
		}

		// Give each slot a private compute destination so two frames can overlap
		ret = vk_create_output_image(frame);
		VK_ERR_RET("vk_create_output_image", ret);
	}

	return VK_SUCCESS;
}

void vk_wait_idle()
{
	// Wait only when a valid logical device owns submissions
	if (fb->vk.device)
		vkDeviceWaitIdle(fb->vk.device);
}

int vk_data_buffer_resize(size_t size)
{
	VkResult ret;
	vk_buffer_t replacement;

	// Recreate the device-local arena after all readers have stopped
	if (!fb->vk.device)
		return 0;
	vkDeviceWaitIdle(fb->vk.device);

	// With one frame in flight on a GPU that shares the CPU's memory, map the arena so that dirty data is written into it
	// directly once the frame's fence has passed, instead of through a staging buffer and a GPU copy
	ret = VK_ERROR_FEATURE_NOT_PRESENT;
	if (RL_VK_FRAMES_IN_FLIGHT==1 && fb->vk.unified_memory)
		ret = vk_create_buffer(&replacement, MAXN(size, 4), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1);

	// Otherwise use device-local memory filled from staging buffers
	if (ret != VK_SUCCESS)
		ret = vk_create_buffer(&replacement, MAXN(size, 4), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
	if (ret != VK_SUCCESS)
	{
		fprintf_rl(stderr, "vk_data_buffer_resize() failed: %s\n", get_vk_error_string(ret));
		return 0;
	}
	vk_destroy_buffer(&fb->vk.resource_data);
	fb->vk.resource_data=replacement;
	fb->vk.dirty_start[0]=0;
	fb->vk.dirty_end[0]=size;
	fb->vk.dirty_count=1;
	return 1;
}

void vk_data_buffer_free()
{
	// Stop resource readers before releasing the packed device arena
	if (fb->vk.device)
		vkDeviceWaitIdle(fb->vk.device);
	vk_destroy_buffer(&fb->vk.resource_data);
	fb->vk.dirty_count=0;
}

void vk_mark_data_dirty(size_t offset, size_t size)
{
	size_t start=offset, end=offset+size, gap_prev, gap_next;
	const size_t gap=4096;
	int i, j, n=fb->vk.dirty_count;

	// Resource changes are uploaded with the next dispatch as a few ranges, so that what stays unchanged between them isn't
	if (size==0)
		return;

	// The ranges the new one overlaps or nearly touches, merged with it as copying a small gap costs less than another copy
	for (i=0; i < n && fb->vk.dirty_end[i] + gap < start; i++);
	for (j=i; j < n && fb->vk.dirty_start[j] <= end + gap; j++)
	{
		start = MINN(start, fb->vk.dirty_start[j]);
		end = MAXN(end, fb->vk.dirty_end[j]);
	}

	// Without room for another range, merge it with its nearest neighbour
	if (j == i && n >= RL_VK_DIRTY_RANGES)
	{
		gap_prev = i > 0 ? start - fb->vk.dirty_end[i-1] : SIZE_MAX;
		gap_next = i < n ? fb->vk.dirty_start[i] - end : SIZE_MAX;
		if (gap_prev <= gap_next)
			start = fb->vk.dirty_start[--i];
		else
			end = fb->vk.dirty_end[j++];
	}

	// Replace the merged ranges with the new one
	memmove(&fb->vk.dirty_start[i+1], &fb->vk.dirty_start[j], (n-j) * sizeof(size_t));
	memmove(&fb->vk.dirty_end[i+1], &fb->vk.dirty_end[j], (n-j) * sizeof(size_t));
	fb->vk.dirty_start[i] = start;
	fb->vk.dirty_end[i] = end;
	fb->vk.dirty_count = n - (j-i) + 1;
}

void vk_mark_swapchain_dirty()
{
	// Request lazy recreation after resize or presentation invalidation
	fb->vk.swapchain_dirty=1;
}

static void vk_update_descriptors(vk_frame_t *frame, VkImageView output_view)
{
	VkDescriptorBufferInfo buffer_info[4] = {
		{ frame->drawq.buffer, 0, VK_WHOLE_SIZE },
		{ frame->sector_pos.buffer, 0, VK_WHOLE_SIZE },
		{ frame->entry_list.buffer, 0, VK_WHOLE_SIZE },
		{ fb->vk.resource_data.buffer, 0, VK_WHOLE_SIZE }
	};
	VkDescriptorImageInfo image_info = { .imageView=output_view, .imageLayout=VK_IMAGE_LAYOUT_GENERAL };
	VkDescriptorImageInfo layer_info[RL_VK_MAX_LAYERS];
	VkWriteDescriptorSet writes[6];

	// The layers' textures, the empty one where there's no layer (the sampler is fixed in the layout)
	for (int i=0; i < RL_VK_MAX_LAYERS; i++)
		layer_info[i] = (VkDescriptorImageInfo) { .sampler=VK_NULL_HANDLE, .imageView=i < fb->vk.layer_count && fb->vk.layer_filter_manual==0 ? fb->vk.layer_image[i].view : fb->vk.empty_image.view, .imageLayout=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };

	// Point this frame's descriptor set at its current resized buffers and image
	memset(writes, 0, sizeof(writes));
	for (uint32_t i=0; i < 4; i++)
	{
		writes[i].sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[i].dstSet=frame->descriptor_set;
		writes[i].dstBinding=i;
		writes[i].descriptorCount=1;
		writes[i].descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		writes[i].pBufferInfo=&buffer_info[i];
	}
	writes[4].sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	writes[4].dstSet=frame->descriptor_set;
	writes[4].dstBinding=4;
	writes[4].descriptorCount=1;
	writes[4].descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
	writes[4].pImageInfo=&image_info;
	writes[5].sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	writes[5].dstSet=frame->descriptor_set;
	writes[5].dstBinding=5;
	writes[5].descriptorCount=RL_VK_MAX_LAYERS;
	writes[5].descriptorType=VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	writes[5].pImageInfo=layer_info;
	vkUpdateDescriptorSets(fb->vk.device, 6, writes, 0, NULL);
}

static VkResult vk_prepare_frame_buffers(vk_frame_t *frame, VkDeviceSize dirty_size, VkImageView output_view)
{
	VkResult ret;
	VkDeviceSize drawq_size=fb->drawq_data[DQ_END]*sizeof(int32_t);
	VkDeviceSize sector_size=fb->sectors*sizeof(int32_t);
	VkDeviceSize entry_size=fb->entry_list_end*sizeof(int32_t);

	// Grow mapped per-frame inputs only when the current compiled lists require it
	ret = vk_ensure_host_buffer(&frame->drawq, drawq_size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
	VK_ERR_RET("vk_ensure_host_buffer(drawq)", ret);
	ret = vk_ensure_host_buffer(&frame->sector_pos, sector_size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
	VK_ERR_RET("vk_ensure_host_buffer(sector_pos)", ret);
	ret = vk_ensure_host_buffer(&frame->entry_list, entry_size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
	VK_ERR_RET("vk_ensure_host_buffer(entry_list)", ret);
	if (dirty_size)
	{
		ret = vk_ensure_host_buffer(&frame->staging, dirty_size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
		VK_ERR_RET("vk_ensure_host_buffer(staging)", ret);
	}

	// Copy compiled CPU lists into this fence-protected slot
	memcpy(frame->drawq.mapped, fb->drawq_data, drawq_size);
	memcpy(frame->sector_pos.mapped, fb->sector_pos, sector_size);
	memcpy(frame->entry_list.mapped, fb->entry_list, entry_size);
	vk_update_descriptors(frame, output_view);
	return VK_SUCCESS;
}

static void vk_record_input_barriers(VkCommandBuffer command_buffer, vk_frame_t *frame, int copied_resource_data)
{
	VkBufferMemoryBarrier barriers[4];
	uint32_t barrier_count=3;

	// Make coherent host writes to the compiled lists visible to compute reads
	memset(barriers, 0, sizeof(barriers));
	vk_buffer_t *host_buffers[3] = { &frame->drawq, &frame->sector_pos, &frame->entry_list };
	for (uint32_t i=0; i < 3; i++)
	{
		barriers[i].sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
		barriers[i].srcAccessMask=VK_ACCESS_HOST_WRITE_BIT;
		barriers[i].dstAccessMask=VK_ACCESS_SHADER_READ_BIT;
		barriers[i].srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
		barriers[i].dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
		barriers[i].buffer=host_buffers[i]->buffer;
		barriers[i].offset=0;
		barriers[i].size=VK_WHOLE_SIZE;
	}

	// Make an optional staging copy, or host writes into a mapped arena, visible to shader resource reads
	if (copied_resource_data || fb->vk.resource_data.mapped)
	{
		barriers[3].sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
		barriers[3].srcAccessMask=copied_resource_data ? VK_ACCESS_TRANSFER_WRITE_BIT : VK_ACCESS_HOST_WRITE_BIT;
		barriers[3].dstAccessMask=VK_ACCESS_SHADER_READ_BIT;
		barriers[3].srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
		barriers[3].dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
		barriers[3].buffer=fb->vk.resource_data.buffer;
		barriers[3].offset=0;
		barriers[3].size=VK_WHOLE_SIZE;
		barrier_count++;
	}
	vkCmdPipelineBarrier(command_buffer, copied_resource_data ? VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT : VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, barrier_count, barriers, 0, NULL);
}

static void vk_collect_frame_timestamps(vk_frame_t *frame)
{
	uint64_t timestamp[2], mask, work_ticks;
	frame_timing_t *timing;
	VkResult ret;

	// Read completed queries only after this slot's fence has signalled
	if (!frame->timestamp_results_pending || !frame->timestamp_pool)
		return;
	ret=vkGetQueryPoolResults(fb->vk.device, frame->timestamp_pool, 0, 2, sizeof(timestamp), timestamp, sizeof(timestamp[0]), VK_QUERY_RESULT_64_BIT);
	frame->timestamp_results_pending=0;
	if (ret!=VK_SUCCESS || frame->timing_index >= fb->timing_count)
		return;

	// Convert the complete compute-through-blit interval like OpenCL event profiling
	mask = fb->vk.timestamp_valid_bits >= 64 ? UINT64_MAX : (UINT64_C(1) << fb->vk.timestamp_valid_bits)-1;
	work_ticks = (timestamp[1]-timestamp[0]) & mask;
	timing = &fb->timing[frame->timing_index];
	timing->thread_start = timing->cl_enqueue_end;
	timing->thread_end = timing->cl_enqueue_end + work_ticks*fb->vk.timestamp_period*1e-9;
}

static void vk_copy_dirty_interval(uint8_t *dst, size_t start, size_t end)
{
	size_t pos = start, s0, s1;

	// Copy the interval from fb->data, except the data table entries whose bytes stayed in their own buffer, copied from there,
	// the entries being in order of position
	for (int i=0; i < fb->data_alloc_table_count; i++)
	{
		cl_data_alloc_t *e = &fb->data_alloc_table[i];
		if (e->copy_at_upload == 0 || e->end <= pos || e->start >= end)
			continue;

		s0 = MAXN(e->start, pos);
		s1 = MINN(e->end, end);
		if (s0 > pos)
			memcpy(&dst[pos-start], &fb->data[pos], s0-pos);
		memcpy(&dst[s0-start], (uint8_t *) e->host_ptr + (s0 - e->start), s1-s0);
		pos = s1;
	}
	if (end > pos)
		memcpy(&dst[pos-start], &fb->data[pos], end-pos);
}

static VkResult vk_wait_frame_fence(VkFence fence)
{
	// Bound frame reuse waits so a stalled submission can report an error
	return vkWaitForFences(fb->vk.device, 1, &fence, VK_TRUE, UINT64_C(2000000000));
}

static int vk_drawq_run_frame()
{
	VkResult ret;
	vk_frame_t *frame;
	uint32_t image_index;
	size_t dirty_size=0;
	VkBufferCopy upload[RL_VK_DIRTY_RANGES];
	uint32_t upload_count=0;
	VkCommandBuffer command_buffer;
	VkSemaphore render_finished;
	int copy_output, direct_upload, direct_output;
	VkImage output_image;

	// Skip zero-sized surfaces while a window is minimised
	if (!fb->vk.initialised || fb->w<=0 || fb->h<=0)
		return 1;

	// Replace a lost surface first, skipping presentation while the window has no native window to make one on
	if (vk_surface_lost && vk_recreate_surface()!=VK_SUCCESS)
		return 1;

	// Recreate presentation resources after resize or surface invalidation
	if (fb->vk.swapchain_dirty)
	{
		vkDeviceWaitIdle(fb->vk.device);
		ret=vk_create_swapchain();
		if (ret==VK_NOT_READY)
			return 1;
		if (ret==VK_ERROR_SURFACE_LOST_KHR)
		{
			vk_surface_lost=1;
			return 1;
		}
		if (ret!=VK_SUCCESS)
			return 0;
	}
	frame=&fb->vk.frame[fb->vk.frame_index];

	// Wait for every resource owned by this frame slot to become reusable
	ret=vk_wait_frame_fence(frame->fence);
	if (ret==VK_TIMEOUT)
	{
		// Report a stalled submission once until the frame completes
		if (!frame->timeout_reported)
		{
			fprintf_rl(stderr, "Vulkan submission fence timed out after 2 seconds\n");
			frame->timeout_reported=1;
		}
		return 0;
	}
	if (ret!=VK_SUCCESS)
		return 0;
	frame->timeout_reported=0;
	vk_collect_frame_timestamps(frame);
	// Synchronize acquisition through the semaphore consumed by the rendering submission
	ret=vkAcquireNextImageKHR(fb->vk.device, fb->vk.swapchain, UINT64_C(2000000000), frame->image_available, VK_NULL_HANDLE, &image_index);
	if (ret==VK_ERROR_OUT_OF_DATE_KHR)
	{
		fb->vk.swapchain_dirty=1;
		return vk_drawq_run_frame();
	}
	if (ret==VK_ERROR_SURFACE_LOST_KHR)
	{
		// Skip this frame and make a new surface on the next one
		vk_surface_lost=1;
		return 1;
	}
	if (ret!=VK_SUCCESS && ret!=VK_SUBOPTIMAL_KHR)
		return 0;
	if (ret==VK_SUBOPTIMAL_KHR && !vk_compositor_rotates)
		fb->vk.swapchain_dirty=1;
	// Select synchronization whose lifetime follows the acquired presentation image
	render_finished=fb->vk.swapchain_render_finished[image_index];
	copy_output=fb->vk.swapchain_extent.width==(uint32_t) fb->w && fb->vk.swapchain_extent.height==(uint32_t) fb->h && (fb->vk.swapchain_format==VK_FORMAT_R8G8B8A8_UNORM || fb->vk.swapchain_format==VK_FORMAT_B8G8R8A8_UNORM);
	// Write an equal-sized frame straight into the swapchain image when it can be a storage image, instead of copying it there
	direct_output=copy_output && fb->vk.swapchain_storage;
	output_image=direct_output ? fb->vk.swapchain_images[image_index] : frame->output_image;

	// Align and clamp the accumulated packed-resource upload ranges, merging those that alignment makes touch
	for (int i=0; i < fb->vk.dirty_count; i++)
	{
		size_t s=fb->vk.dirty_start[i] & ~(size_t) 3, e=MINN((fb->vk.dirty_end[i]+3) & ~(size_t) 3, fb->data_cl_as);
		if (e <= s)
			continue;
		if (upload_count && s <= upload[upload_count-1].dstOffset + upload[upload_count-1].size)
			upload[upload_count-1].size = MAXN(e, upload[upload_count-1].dstOffset + upload[upload_count-1].size) - upload[upload_count-1].dstOffset;
		else
			upload[upload_count++] = (VkBufferCopy) { .srcOffset=0, .dstOffset=s, .size=e-s };
	}

	// Each range's place in the staging buffer, one after the other
	for (uint32_t i=0; i < upload_count; i++)
	{
		upload[i].srcOffset = dirty_size;
		dirty_size += upload[i].size;
	}

	// Write dirty data straight into a mapped arena, which the GPU stopped reading when the fence passed, or into staging
	direct_upload=fb->vk.resource_data.mapped!=NULL;

	// The layers' textures made at their sizes before the descriptors point at them
	if (vk_layers_prepare() != VK_SUCCESS)
		fprintf_rl(stderr, "vk_layers_prepare() failed, layers are blitted again from the next frame\n");
	ret=vk_prepare_frame_buffers(frame, direct_upload ? 0 : dirty_size, direct_output ? fb->vk.swapchain_views[image_index] : frame->output_view);
	if (ret!=VK_SUCCESS)
		return 0;
	for (uint32_t i=0; i < upload_count; i++)
		vk_copy_dirty_interval(direct_upload ? (uint8_t *) fb->vk.resource_data.mapped + upload[i].dstOffset : (uint8_t *) frame->staging.mapped + upload[i].srcOffset,
			upload[i].dstOffset, upload[i].dstOffset + upload[i].size);
	// End the copy interval immediately after the actual host memory copies
	fb->timing[fb->timing_index].cl_copy_end=get_time_hr();

	// Reset synchronization only after every fallible CPU preparation step succeeded
	vkResetFences(fb->vk.device, 1, &frame->fence);
	vkResetCommandBuffer(frame->command_buffer, 0);
	command_buffer=frame->command_buffer;
	VkCommandBufferBeginInfo begin_info = { .sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
	ret=vkBeginCommandBuffer(command_buffer, &begin_info);
	if (ret!=VK_SUCCESS)
		return 0;
	if (frame->timestamp_pool)
		vkCmdResetQueryPool(command_buffer, frame->timestamp_pool, 0, 2);

	// Upload the dirty asset ranges from staging before interpreting this frame's queue
	if (dirty_size && !direct_upload)
		vkCmdCopyBuffer(command_buffer, frame->staging.buffer, fb->vk.resource_data.buffer, upload_count, upload);
	vk_record_input_barriers(command_buffer, frame, dirty_size!=0 && !direct_upload);

	// The layers' changed rows copied into their textures from the uploaded resource data
	vk_layers_record(command_buffer);

	// Transition the acquired swapchain image into compute storage after the acquisition semaphore wait at the compute stage
	if (direct_output)
	{
		VkImageMemoryBarrier swap_to_compute = { .sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask=0, .dstAccessMask=VK_ACCESS_SHADER_WRITE_BIT, .oldLayout=VK_IMAGE_LAYOUT_UNDEFINED, .newLayout=VK_IMAGE_LAYOUT_GENERAL, .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .image=output_image, .subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1} };
		vkCmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &swap_to_compute);
	}
	// Or transition this slot's output from its previous transfer use into compute storage
	else
	{
		VkImageMemoryBarrier output_to_compute = { .sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask=frame->output_layout_initialised ? VK_ACCESS_TRANSFER_READ_BIT : 0, .dstAccessMask=VK_ACCESS_SHADER_WRITE_BIT, .oldLayout=frame->output_layout_initialised ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED, .newLayout=VK_IMAGE_LAYOUT_GENERAL, .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .image=output_image, .subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1} };
		vkCmdPipelineBarrier(command_buffer, frame->output_layout_initialised ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &output_to_compute);
	}

	// Dispatch one shader invocation for each eight-by-eight tile covering the framebuffer
	vk_drawq_constants_t constants = { fb->w, fb->h, fb->sector_w, fb->sector_size, rand32(), (copy_output && fb->vk.swapchain_format==VK_FORMAT_B8G8R8A8_UNORM) | (fb->dither_off ? 2 : 0) };

	// The output transfer, encoded by the shader's last step: gamma (2.2 by default) or sRGB
	if (fb->output_transfer == FB_OUTPUT_GAMMA)
		constants.output_gamma_inv = 1. / (fb->output_gamma > 0. ? fb->output_gamma : 2.2);

	// The layers composited at the start of the shader
	constants.layer_count = fb->vk.layer_count;
	for (int i=0; i < fb->vk.layer_count; i++)
	{
		memcpy(constants.layer_map[i], fb->vk.layer[i].map, sizeof(constants.layer_map[i]));
		constants.layer_flags[i] = fb->vk.layer[i].flags;
		constants.layer_offset[i] = fb->vk.layer[i].offset;
	}
	vkCmdBindPipeline(command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, fb->vk.compute_pipeline);
	if (frame->timestamp_pool)
		vkCmdWriteTimestamp(command_buffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, frame->timestamp_pool, 0);
	vkCmdBindDescriptorSets(command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, fb->vk.pipeline_layout, 0, 1, &frame->descriptor_set, 0, NULL);
	vkCmdPushConstants(command_buffer, fb->vk.pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(constants), &constants);
	vkCmdDispatch(command_buffer, ceil_rshift(fb->w, 3), ceil_rshift(fb->h, 3), 1);

	// Hand a directly written swapchain image to presentation once the compute writes are done
	if (direct_output)
	{
		if (frame->timestamp_pool)
			vkCmdWriteTimestamp(command_buffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, frame->timestamp_pool, 1);
		VkImageMemoryBarrier compute_to_present = { .sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask=0, .oldLayout=VK_IMAGE_LAYOUT_GENERAL, .newLayout=VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .image=output_image, .subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1} };
		vkCmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &compute_to_present);
	}
	else
	{
		// Make the completed compute image readable by the transfer engine
		VkImageMemoryBarrier output_to_transfer = { .sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT, .oldLayout=VK_IMAGE_LAYOUT_GENERAL, .newLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .image=frame->output_image, .subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1} };
		vkCmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &output_to_transfer);

		// Chain the layout transition to the acquisition semaphore wait at the transfer stage
		VkImageMemoryBarrier swap_to_transfer = { .sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask=0, .dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout=VK_IMAGE_LAYOUT_UNDEFINED, .newLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .image=fb->vk.swapchain_images[image_index], .subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1} };
		vkCmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &swap_to_transfer);

		// Copy equal-sized frames directly and reserve format-converting blits for scaled output
		if (copy_output)
		{
			VkImageCopy copy = { .srcSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1}, .srcOffset={0,0,0}, .dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1}, .dstOffset={0,0,0}, .extent={fb->w,fb->h,1} };
			vkCmdCopyImage(command_buffer, frame->output_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, fb->vk.swapchain_images[image_index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
		}
		else
		{
			VkImageBlit blit = { .srcSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1}, .srcOffsets={{0,0,0},{fb->w,fb->h,1}}, .dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1}, .dstOffsets={{0,0,0},{(int32_t) fb->vk.swapchain_extent.width,(int32_t) fb->vk.swapchain_extent.height,1}} };
			vkCmdBlitImage(command_buffer, frame->output_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, fb->vk.swapchain_images[image_index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
		}



		// Mark completion of the complete GPU workload
		if (frame->timestamp_pool)
			vkCmdWriteTimestamp(command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT, frame->timestamp_pool, 1);

		// Hand the fully written swapchain image back to the presentation engine
		VkImageMemoryBarrier swap_to_present = { .sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask=0, .oldLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .newLayout=VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED, .image=fb->vk.swapchain_images[image_index], .subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1} };
		// Finish transfer writes before handing the image to presentation
		vkCmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &swap_to_present);
	}
	ret=vkEndCommandBuffer(command_buffer);
	if (ret!=VK_SUCCESS)
		return 0;

	// Let compute execute early while acquisition gates only the transfer stage, unless compute writes the acquired image
	VkPipelineStageFlags wait_stage=direct_output ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT;
	VkSubmitInfo submit_info = { .sType=VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount=1, .pWaitSemaphores=&frame->image_available, .pWaitDstStageMask=&wait_stage, .commandBufferCount=1, .pCommandBuffers=&command_buffer, .signalSemaphoreCount=1, .pSignalSemaphores=&render_finished };
	ret=vkQueueSubmit(fb->vk.queue, 1, &submit_info, frame->fence);
	if (ret!=VK_SUCCESS)
		return 0;
	// Associate timestamp results with the timing slot for this submitted frame
	if (frame->timestamp_pool)
	{
		frame->timing_index=fb->timing_index;
		frame->timestamp_results_pending=1;
	}
	// End backend enqueue timing before the potentially pacing presentation call
	fb->timing[fb->timing_index].cl_enqueue_end=get_time_hr();

	// Queue FIFO presentation and defer resize recovery until the next frame
	VkPresentInfoKHR present_info = { .sType=VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount=1, .pWaitSemaphores=&render_finished, .swapchainCount=1, .pSwapchains=&fb->vk.swapchain, .pImageIndices=&image_index };

	// Each frame gets an id with the presentation timing, by which the presentation engine reports when it was shown
	// and the earliest time it may be shown (see vk_set_desired_present_time())
	VkPresentTimeGOOGLE present_time = { .presentID = fb->vk.present_id + 1, .desiredPresentTime = fb->vk.desired_present_ns };
	fb->vk.desired_present_ns = 0;
	VkPresentTimesInfoGOOGLE present_times = { .sType=VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE, .swapchainCount=1, .pTimes=&present_time };
	if (fb->vk.display_timing)
		present_info.pNext = &present_times;
	ret=vkQueuePresentKHR(fb->vk.queue, &present_info);
	if (fb->vk.display_timing && (ret==VK_SUCCESS || ret==VK_SUBOPTIMAL_KHR))
	{
		// When the frame was queued, to find how long before being shown frames must be queued
		fb->vk.present_id++;
		#ifdef RL_VK_DISPLAY_TIMING
		fb->vk.queued_ns[fb->vk.present_id % 64] = vk_monotonic_ns();
		#endif
	}
	if (ret==VK_ERROR_OUT_OF_DATE_KHR || (ret==VK_SUBOPTIMAL_KHR && !vk_compositor_rotates))
		fb->vk.swapchain_dirty=1;
	else if (ret==VK_ERROR_SURFACE_LOST_KHR)
		vk_surface_lost=1;
	else if (ret!=VK_SUCCESS && ret!=VK_SUBOPTIMAL_KHR)
		return 0;

	#ifdef _WIN32
	// Cover the parent window only after Vulkan has a complete presented frame
	vk_show_surface_window();
	#endif

	// Commit frame ownership and clear the uploaded dirty interval
	if (!direct_output)
		frame->output_layout_initialised=1;
	fb->vk.dirty_count=0;
	fb->vk.frame_index=(fb->vk.frame_index+1)%RL_VK_FRAMES_IN_FLIGHT;
	return 1;
}

int vk_drawq_run()
{
	// The layers added for this frame are only for this frame, whether it was presented or skipped
	int ret = vk_drawq_run_frame();
	fb->vk.layer_count = 0;
	return ret;
}

void vk_set_desired_present_time(double seconds_from_now)
{
	// The next frame presented won't be shown before this time from now, so that one ready early is held for its turn instead of
	// being shown at an earlier refresh, with presentation timing (VK_GOOGLE_display_timing), as soon as possible otherwise
	#ifdef RL_VK_DISPLAY_TIMING
	fb->vk.desired_present_ns = seconds_from_now > 0. && seconds_from_now < 1. ? vk_monotonic_ns() + (uint64_t) (seconds_from_now * 1e9) : 0;
	#else
	(void) seconds_from_now;
	#endif
}

#ifdef RL_VK_DISPLAY_TIMING
static uint64_t vk_second_longest(const uint64_t *v, uint32_t n)
{
	uint64_t a = 0, b = 0;

	// The second longest of n times, the longest when there's only one
	for (uint32_t i=0; i < n; i++)
	{
		if (v[i] > a)
		{
			b = a;
			a = v[i];
		}
		else if (v[i] > b)
			b = v[i];
	}
	return n > 1 ? b : a;
}
#endif

int vk_present_timing(uint32_t *presented_id, uint32_t *shown_id, double *shown_ago, double *refresh_period, double *present_lead)
{
	// The id of the latest frame presented, the latest frame known to have been shown and how many seconds ago, and the display's
	// refresh period in seconds, returning 0 when there's no presentation timing or nothing was shown yet
	#ifdef RL_VK_DISPLAY_TIMING
	if (!fb->vk.display_timing || fb->vk.swapchain == VK_NULL_HANDLE)
		return 0;

	// The refresh period, asked for again about every half second since the display's rate can change
	if (fb->vk.refresh_ns == 0 || ++fb->vk.refresh_check >= 30)
	{
		VkRefreshCycleDurationGOOGLE refresh = {0};
		if (fb->vk.get_refresh_cycle_duration(fb->vk.device, fb->vk.swapchain, &refresh) == VK_SUCCESS)
			fb->vk.refresh_ns = refresh.refreshDuration;
		fb->vk.refresh_check = 0;
	}

	// The frames shown since the last call, keeping the latest
	VkPastPresentationTimingGOOGLE past[8];
	for (int pass=0; pass < 8; pass++)
	{
		uint32_t count = sizeof(past)/sizeof(*past);
		VkResult ret = fb->vk.get_past_presentation_timing(fb->vk.device, fb->vk.swapchain, &count, past);
		if (ret != VK_SUCCESS && ret != VK_INCOMPLETE)
			break;
		for (uint32_t i=0; i < count; i++)
			if (past[i].presentID > fb->vk.shown_id && past[i].actualPresentTime)
			{
				fb->vk.shown_id = past[i].presentID;
				fb->vk.shown_ns = past[i].actualPresentTime;

				// How long before being shown this frame had to be queued: from its queueing to its showing, less how much later it could
				// have been queued, the second longest of the latest 32 being the lead frames need, which a single late frame doesn't change
				uint64_t q = fb->vk.queued_ns[past[i].presentID % 64];
				if (q && past[i].presentID + 64 > fb->vk.present_id && past[i].actualPresentTime > q)
				{
					int64_t lead = (int64_t) (past[i].actualPresentTime - q) - (int64_t) past[i].presentMargin;
					lead = MINN(MAXN(lead, 0), 4 * (int64_t) fb->vk.refresh_ns);
					fb->vk.lead_recent[fb->vk.lead_count++ % 32] = (uint64_t) lead;
					fb->vk.lead_ns = vk_second_longest(fb->vk.lead_recent, MINN(fb->vk.lead_count, 32));
				}
			}
		if (ret != VK_INCOMPLETE)
			break;
	}
	if (fb->vk.shown_id == 0 || fb->vk.refresh_ns == 0)
		return 0;

	*presented_id = fb->vk.present_id;
	*shown_id = fb->vk.shown_id;
	uint64_t now = vk_monotonic_ns();
	*shown_ago = now > fb->vk.shown_ns ? (double) (now - fb->vk.shown_ns) * 1e-9 : 0.;
	*refresh_period = (double) fb->vk.refresh_ns * 1e-9;
	*present_lead = (double) fb->vk.lead_ns * 1e-9;
	return 1;
	#else
	(void) presented_id; (void) shown_id; (void) shown_ago; (void) refresh_period; (void) present_lead;
	return 0;
	#endif
}

int vk_init()
{
	VkResult ret;
	VkFormatProperties output_properties, swapchain_properties;

	// Reactivate retained Vulkan objects by recreating their presentation chain
	if (fb->vk.initialised)
	{
		ret=vkDeviceWaitIdle(fb->vk.device);
		VK_ERR_RET("vkDeviceWaitIdle", ret);
		ret=vk_create_swapchain();
		VK_ERR_RET("vk_create_swapchain", ret);
		for (int i=0; i < RL_VK_FRAMES_IN_FLIGHT; i++)
			fb->vk.frame[i].timestamp_results_pending=0;
		fb->vk.frame_index=0;
		fb->vk.dirty_count=0;
		return VK_SUCCESS;
	}

	// Start from an empty state so partial initialization can share teardown
	memset(&fb->vk, 0, sizeof(fb->vk));
	#ifdef _WIN32
	// Create a dedicated native presentation target before binding Vulkan WSI
	ret=vk_create_surface_window();
	if (ret!=VK_SUCCESS)
		goto fail;
	#endif
	ret=vk_create_instance_surface();
	if (ret!=VK_SUCCESS)
		goto fail;
	ret=vk_select_device();
	if (ret!=VK_SUCCESS)
		goto fail;
	ret=vk_create_swapchain();
	if (ret!=VK_SUCCESS)
		goto fail;

	// Require storage output and nearest blits for the selected formats
	vkGetPhysicalDeviceFormatProperties(fb->vk.gpu, VK_FORMAT_R8G8B8A8_UNORM, &output_properties);
	vkGetPhysicalDeviceFormatProperties(fb->vk.gpu, fb->vk.swapchain_format, &swapchain_properties);
	if (!(output_properties.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) || !(output_properties.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) || !(swapchain_properties.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT))
	{
		ret=VK_ERROR_FORMAT_NOT_SUPPORTED;
		goto fail;
	}

	// Create the shader pipeline and all independently reusable frame slots
	ret=vk_create_pipeline();
	if (ret!=VK_SUCCESS)
		goto fail;
	ret=vk_create_frames();
	if (ret!=VK_SUCCESS)
		goto fail;
	fb->vk.initialised=1;
	return VK_SUCCESS;

fail:
	// Release every object created before the failed initialization step
	fprintf_rl(stderr, "vk_init() failed: %s\n", get_vk_error_string(ret));
	vk_deinit();
	return ret;
}

void vk_suspend()
{
	// Finish Vulkan work while retaining its independent child presentation chain
	if (fb->vk.device)
		vkDeviceWaitIdle(fb->vk.device);
}

void vk_deinit()
{
	// Finish the small set of in-flight frames before reversing ownership
	if (fb->vk.device)
		vkDeviceWaitIdle(fb->vk.device);

	for (int i=0; i < RL_VK_FRAMES_IN_FLIGHT; i++)
	{
		vk_frame_t *frame=&fb->vk.frame[i];

		// Release per-frame mapped inputs, output images, and synchronization
		if (fb->vk.device)
		{
			vk_destroy_buffer(&frame->staging);
			vk_destroy_buffer(&frame->drawq);
			vk_destroy_buffer(&frame->sector_pos);
			vk_destroy_buffer(&frame->entry_list);
			if (frame->output_view)
				vkDestroyImageView(fb->vk.device, frame->output_view, NULL);
			if (frame->output_image)
				vkDestroyImage(fb->vk.device, frame->output_image, NULL);
			if (frame->output_memory)
				vkFreeMemory(fb->vk.device, frame->output_memory, NULL);
			if (frame->image_available)
				vkDestroySemaphore(fb->vk.device, frame->image_available, NULL);
			if (frame->fence)
				vkDestroyFence(fb->vk.device, frame->fence, NULL);
			if (frame->timestamp_pool)
				vkDestroyQueryPool(fb->vk.device, frame->timestamp_pool, NULL);
		}
	}

	// Release shared compute, descriptor, data, and swapchain resources
	if (fb->vk.device)
	{
		vk_destroy_buffer(&fb->vk.resource_data);
		for (int i=0; i < RL_VK_MAX_LAYERS; i++)
			vk_destroy_layer_image(&fb->vk.layer_image[i]);
		vk_destroy_layer_image(&fb->vk.empty_image);
		if (fb->vk.layer_sampler)
			vkDestroySampler(fb->vk.device, fb->vk.layer_sampler, NULL);
		if (fb->vk.compute_pipeline)
			vkDestroyPipeline(fb->vk.device, fb->vk.compute_pipeline, NULL);
		if (fb->vk.pipeline_layout)
			vkDestroyPipelineLayout(fb->vk.device, fb->vk.pipeline_layout, NULL);
		if (fb->vk.descriptor_pool)
			vkDestroyDescriptorPool(fb->vk.device, fb->vk.descriptor_pool, NULL);
		if (fb->vk.descriptor_layout)
			vkDestroyDescriptorSetLayout(fb->vk.device, fb->vk.descriptor_layout, NULL);
		vk_destroy_swapchain();
		if (fb->vk.command_pool)
			vkDestroyCommandPool(fb->vk.device, fb->vk.command_pool, NULL);
		vkDestroyDevice(fb->vk.device, NULL);
	}

	// Release the window surface and instance last, then permit clean reinitialization
	if (fb->vk.surface && fb->vk.instance)
		vkDestroySurfaceKHR(fb->vk.instance, fb->vk.surface, NULL);
	#ifdef _WIN32
	// Destroy the child only after its Vulkan surface has been released
	if (fb->vk.surface_window)
		DestroyWindow(fb->vk.surface_window);
	#endif
	if (fb->vk.instance)
		vkDestroyInstance(fb->vk.instance, NULL);
	memset(&fb->vk, 0, sizeof(fb->vk));
}

#endif
