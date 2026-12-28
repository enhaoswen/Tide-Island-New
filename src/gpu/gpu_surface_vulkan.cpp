#define VK_USE_PLATFORM_WAYLAND_KHR

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include <wayland-client.h>

#include "gpu/driver_probe.hpp"
#include "gpu/gpu_select.hpp"
#include "gpu/gpu_surface.hpp"
#include "utils/log.hpp"
#include "utils/page_allocator.hpp"

using namespace std;

namespace {

using Clock = chrono::steady_clock;
using Uuid  = array<uint8_t, VK_UUID_SIZE>;

// Matches sokol-gfx's frames in flight, so an acquire semaphore is only reused
// after the frame that waited on it has completed.
constexpr uint32_t k_frames_in_flight{SG_NUM_INFLIGHT_FRAMES};
constexpr uint64_t k_acquire_timeout_ns{250'000'000};
constexpr auto     k_probe_timeout{chrono::milliseconds(1500)};
constexpr auto     k_selection_timeout{chrono::milliseconds(4000)};
constexpr auto     k_driver_files_env{"VK_DRIVER_FILES"};

struct DeviceChoice {
	VkPhysicalDevice device_{};
	uint32_t         queue_family_{};
};

VkInstance       instance{};
VkPhysicalDevice physical_device{};
VkDevice         device{};
VkQueue          queue{};
uint32_t         queue_family{};
bool             is_nvidia_driver{false};

VkSurfaceFormatKHR          surface_format{};
sg_pixel_format             sg_format{SG_PIXELFORMAT_NONE};
VkPresentModeKHR            present_mode{VK_PRESENT_MODE_FIFO_KHR};
VkCompositeAlphaFlagBitsKHR composite_alpha{VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR};

// Drivers return a handful; a fixed array keeps the window free of heap blocks.
constexpr uint32_t k_max_images{16};

}

namespace GpuSurface {

struct Window : PageAllocated {
	VkSurfaceKHR                     vk_surface{};
	VkSwapchainKHR                   swapchain{};
	VkExtent2D                       extent{};
	uint32_t                         image_count{};
	array<VkImage, k_max_images>     images{};
	array<VkImageView, k_max_images> views{};
	array<VkSemaphore, k_max_images> render_finished{}; // one per image: reusable once that image is acquired again
	bool                             is_out_of_date{false};

	array<VkSemaphore, k_frames_in_flight> acquire_semaphores{};
	array<VkFence, k_frames_in_flight>     frame_fences{};
	array<bool, k_frames_in_flight>        is_fence_pending{};
	uint32_t                               frame_slot{};
	uint32_t                               image_index{};
	bool                                   is_acquired{false};
};

}

namespace {

using GpuSurface::Window;

void check(VkResult result, string_view what) {
	if(result != VK_SUCCESS) {
		Log::fatal("{} failed ({})", what, static_cast<int>(result));
	}
}

bool has_extension(const vector<VkExtensionProperties>& extensions, string_view name) {
	return ranges::any_of(extensions, [&](const auto& e) { return name == e.extensionName; });
}

vector<VkExtensionProperties> device_extensions(VkPhysicalDevice candidate) {
	uint32_t count{};
	vkEnumerateDeviceExtensionProperties(candidate, nullptr, &count, nullptr);
	vector<VkExtensionProperties> result(count);
	vkEnumerateDeviceExtensionProperties(candidate, nullptr, &count, result.data());
	return result;
}

// sokol-gfx's Vulkan backend is built on Vulkan 1.3 dynamic rendering, synchronization2
// and descriptor buffers.
bool is_supported(VkPhysicalDevice candidate) {
	VkPhysicalDeviceProperties properties{};
	vkGetPhysicalDeviceProperties(candidate, &properties);
	if(properties.apiVersion < VK_API_VERSION_1_3) {
		return false;
	}
	const auto extensions{device_extensions(candidate)};
	if(!has_extension(extensions, VK_KHR_SWAPCHAIN_EXTENSION_NAME) ||
		!has_extension(extensions, VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME)) {
		return false;
	}
	VkPhysicalDeviceDescriptorBufferFeaturesEXT descriptor_buffer{};
	descriptor_buffer.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT;
	VkPhysicalDeviceVulkan13Features vulkan13{};
	vulkan13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
	vulkan13.pNext = &descriptor_buffer;
	VkPhysicalDeviceVulkan12Features vulkan12{};
	vulkan12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
	vulkan12.pNext = &vulkan13;
	VkPhysicalDeviceFeatures2 features{};
	features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
	features.pNext = &vulkan12;
	vkGetPhysicalDeviceFeatures2(candidate, &features);
	return vulkan12.bufferDeviceAddress && vulkan13.dynamicRendering && vulkan13.synchronization2 &&
		descriptor_buffer.descriptorBuffer;
}

optional<uint32_t> find_queue_family(VkPhysicalDevice candidate, VkSurfaceKHR target) {
	uint32_t count{};
	vkGetPhysicalDeviceQueueFamilyProperties(candidate, &count, nullptr);
	vector<VkQueueFamilyProperties> families(count);
	vkGetPhysicalDeviceQueueFamilyProperties(candidate, &count, families.data());
	for(uint32_t i{}; i < count; ++i) {
		VkBool32 can_present{VK_FALSE};
		if((families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) &&
			vkGetPhysicalDeviceSurfaceSupportKHR(candidate, i, target, &can_present) == VK_SUCCESS && can_present) {
			return i;
		}
	}
	return nullopt;
}

// Takes the first usable device in loader order. On hybrid systems Mesa's
// device-select layer puts the compositor's GPU first, which avoids cross-GPU
// copies. TIDE_VK_DEVICE=<name substring> overrides the choice.
optional<DeviceChoice> pick_device(VkInstance from, VkSurfaceKHR target) {
	uint32_t count{};
	if(vkEnumeratePhysicalDevices(from, &count, nullptr) != VK_SUCCESS || count == 0) {
		return nullopt;
	}
	vector<VkPhysicalDevice> devices(count);
	vkEnumeratePhysicalDevices(from, &count, devices.data());

	const char* wanted{getenv("TIDE_VK_DEVICE")};
	for(const auto candidate : devices) {
		VkPhysicalDeviceProperties properties{};
		vkGetPhysicalDeviceProperties(candidate, &properties);
		if(wanted && *wanted != '\0' && !string_view(properties.deviceName).contains(wanted)) {
			continue;
		}
		if(!is_supported(candidate)) {
			continue;
		}
		if(const auto family{find_queue_family(candidate, target)}) {
			return DeviceChoice{candidate, *family};
		}
	}
	return nullopt;
}

VkInstance create_instance(bool is_probe) {
	vector<const char*> extensions{VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME};
	vector<const char*> layers{};
#ifndef NDEBUG
	// sokol-gfx debug builds name objects through VK_EXT_debug_utils.
	extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
#endif
	if(const char* value{getenv("TIDE_VK_VALIDATION")}; !is_probe && value && string_view(value) == "1") {
		constexpr string_view k_validation{"VK_LAYER_KHRONOS_validation"};
		uint32_t              count{};
		vkEnumerateInstanceLayerProperties(&count, nullptr);
		vector<VkLayerProperties> available(count);
		vkEnumerateInstanceLayerProperties(&count, available.data());
		if(ranges::any_of(available, [&](const auto& layer) { return k_validation == layer.layerName; })) {
			layers.push_back(k_validation.data());
		} else {
			Log::logger(Log::LogLevel::Warning, "TIDE_VK_VALIDATION=1 but {} is not installed", k_validation);
		}
	}

	VkApplicationInfo app{};
	app.sType            = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	app.pApplicationName = "tide-island";
	app.apiVersion       = VK_API_VERSION_1_3;

	VkInstanceCreateInfo info{};
	info.sType                   = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	info.pApplicationInfo        = &app;
	info.enabledExtensionCount   = static_cast<uint32_t>(extensions.size());
	info.ppEnabledExtensionNames = extensions.data();
	info.enabledLayerCount       = static_cast<uint32_t>(layers.size());
	info.ppEnabledLayerNames     = layers.data();

	VkInstance result{};
	if(const auto status{vkCreateInstance(&info, nullptr, &result)}; status != VK_SUCCESS) {
		if(is_probe) {
			return VK_NULL_HANDLE;
		}
		GpuSelect::fall_back_to_gles(
			format("vkCreateInstance failed ({}); is a Vulkan 1.3 driver installed?", static_cast<int>(status)));
	}
	return result;
}

VkSurfaceKHR create_surface(VkInstance from, wl_display* display, wl_surface* surface) {
	VkWaylandSurfaceCreateInfoKHR info{};
	info.sType   = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR;
	info.display = display;
	info.surface = surface;
	VkSurfaceKHR result{};
	if(vkCreateWaylandSurfaceKHR(from, &info, nullptr, &result) != VK_SUCCESS) {
		return VK_NULL_HANDLE;
	}
	return result;
}

void create_device() {
	const float queue_priority{1.f};

	VkDeviceQueueCreateInfo queue_info{};
	queue_info.sType            = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
	queue_info.queueFamilyIndex = queue_family;
	queue_info.queueCount       = 1;
	queue_info.pQueuePriorities = &queue_priority;

	VkPhysicalDeviceDescriptorBufferFeaturesEXT descriptor_buffer{};
	descriptor_buffer.sType            = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT;
	descriptor_buffer.descriptorBuffer = VK_TRUE;
	VkPhysicalDeviceVulkan13Features vulkan13{};
	vulkan13.sType            = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
	vulkan13.pNext            = &descriptor_buffer;
	vulkan13.dynamicRendering = VK_TRUE;
	vulkan13.synchronization2 = VK_TRUE;
	VkPhysicalDeviceVulkan12Features vulkan12{};
	vulkan12.sType               = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
	vulkan12.pNext               = &vulkan13;
	vulkan12.bufferDeviceAddress = VK_TRUE;
	VkPhysicalDeviceFeatures2 features{};
	features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
	features.pNext = &vulkan12;

	vector<const char*> extensions{VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME};
	// Optional: lets Dmabuf share buffers with the compositor. physical_device_drm has no functions, but Dmabuf
	// needs its properties.
	constexpr array k_sharing_extensions{
		VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
		VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
		VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
		VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
		VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME,
	};
	const auto available{device_extensions(physical_device)};
	if(ranges::all_of(k_sharing_extensions, [&](const char* name) { return has_extension(available, name); }))
		extensions.insert(extensions.end(), k_sharing_extensions.begin(), k_sharing_extensions.end());

	VkDeviceCreateInfo info{};
	info.sType                   = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
	info.pNext                   = &features;
	info.queueCreateInfoCount    = 1;
	info.pQueueCreateInfos       = &queue_info;
	info.enabledExtensionCount   = static_cast<uint32_t>(extensions.size());
	info.ppEnabledExtensionNames = extensions.data();
	check(vkCreateDevice(physical_device, &info, nullptr, &device), "vkCreateDevice");
	vkGetDeviceQueue(device, queue_family, 0, &queue);
}

// Every window is on the same compositor and device, so what the first one offers holds for all.
void choose_surface_properties(VkSurfaceKHR vk_surface) {
	uint32_t count{};
	vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device, vk_surface, &count, nullptr);
	vector<VkSurfaceFormatKHR> formats(count);
	vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device, vk_surface, &count, formats.data());
	// UNORM, not SRGB: blending must match the GLES backend, which writes unconverted values.
	for(const auto& [format, pixel_format] :
	    {pair{VK_FORMAT_B8G8R8A8_UNORM, SG_PIXELFORMAT_BGRA8}, pair{VK_FORMAT_R8G8B8A8_UNORM, SG_PIXELFORMAT_RGBA8}}) {
		const auto found{ranges::find_if(formats,
			[&](const auto& f) { return f.format == format && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR; })};
		if(found != formats.end()) {
			surface_format = *found;
			sg_format      = pixel_format;
			break;
		}
	}
	if(sg_format == SG_PIXELFORMAT_NONE) {
		GpuSelect::fall_back_to_gles("Vulkan surface offers no 8-bit BGRA/RGBA UNORM format");
	}

	vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device, vk_surface, &count, nullptr);
	vector<VkPresentModeKHR> modes(count);
	vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device, vk_surface, &count, modes.data());
	// Like swap interval 0 on EGL: the main loop paces frames itself, and FIFO lets
	// drivers attach wp_fifo_v1 / wp_commit_timing_v1, which on Hyprland splits a
	// resize's layer size and buffer across frames. TIDE_VK_PRESENT_MODE overrides.
	vector<VkPresentModeKHR> preferred{VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR};
	if(const char* value{getenv("TIDE_VK_PRESENT_MODE")}; value) {
		const string_view name{value};
		if(name == "fifo")
			preferred = {VK_PRESENT_MODE_FIFO_KHR};
		else if(name == "mailbox")
			preferred = {VK_PRESENT_MODE_MAILBOX_KHR};
		else if(name == "immediate")
			preferred = {VK_PRESENT_MODE_IMMEDIATE_KHR};
	}
	present_mode = VK_PRESENT_MODE_FIFO_KHR; // always supported
	for(const auto mode : preferred) {
		if(ranges::contains(modes, mode)) {
			present_mode = mode;
			break;
		}
	}

	VkSurfaceCapabilitiesKHR capabilities{};
	check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_device, vk_surface, &capabilities),
		"vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
	// Wayland buffers are premultiplied, which is what the blend state produces.
	for(const auto alpha : {VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
	                        VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
	                        VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR}) {
		if(capabilities.supportedCompositeAlpha & alpha) {
			composite_alpha = alpha;
			break;
		}
	}
	if(composite_alpha == VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) {
		Log::logger(Log::LogLevel::Warning, "Vulkan surface does not support transparency");
	}
}

void destroy_swapchain_resources(Window& window) {
	for(uint32_t i{}; i < window.image_count; ++i) {
		vkDestroyImageView(device, window.views[i], nullptr);
		vkDestroySemaphore(device, window.render_finished[i], nullptr);
	}
	window.image_count = 0;
}

VkSemaphore create_semaphore() {
	VkSemaphoreCreateInfo info{};
	info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
	VkSemaphore result{};
	check(vkCreateSemaphore(device, &info, nullptr, &result), "vkCreateSemaphore");
	return result;
}

void create_swapchain(Window& window, uint32_t width, uint32_t height) {
	VkSurfaceCapabilitiesKHR capabilities{};
	check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_device, window.vk_surface, &capabilities),
		"vkGetPhysicalDeviceSurfaceCapabilitiesKHR");

	// Wayland lets the client pick the extent (currentExtent is 0xFFFFFFFF).
	window.extent = {
		clamp(width, capabilities.minImageExtent.width, capabilities.maxImageExtent.width),
		clamp(height, capabilities.minImageExtent.height, capabilities.maxImageExtent.height),
	};

	// The minimum image count keeps swapchain memory as small as the driver allows.
	VkSwapchainCreateInfoKHR info{};
	info.sType            = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
	info.surface          = window.vk_surface;
	info.minImageCount    = capabilities.minImageCount;
	info.imageFormat      = surface_format.format;
	info.imageColorSpace  = surface_format.colorSpace;
	info.imageExtent      = window.extent;
	info.imageArrayLayers = 1;
	info.imageUsage       = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
	info.preTransform     = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
	info.compositeAlpha   = composite_alpha;
	info.presentMode      = present_mode;
	info.clipped          = VK_TRUE;
	info.oldSwapchain     = window.swapchain;

	VkSwapchainKHR created{};
	check(vkCreateSwapchainKHR(device, &info, nullptr, &created), "vkCreateSwapchainKHR");
	destroy_swapchain_resources(window);
	if(window.swapchain) {
		vkDestroySwapchainKHR(device, window.swapchain, nullptr);
	}
	window.swapchain = created;

	uint32_t count{};
	vkGetSwapchainImagesKHR(device, window.swapchain, &count, nullptr);
	if(count > k_max_images) {
		Log::fatal("Vulkan swapchain has too many images: {}", count);
	}
	vkGetSwapchainImagesKHR(device, window.swapchain, &count, window.images.data());
	for(uint32_t i{}; i < count; ++i) {
		VkImageViewCreateInfo view_info{};
		view_info.sType                       = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		view_info.image                       = window.images[i];
		view_info.viewType                    = VK_IMAGE_VIEW_TYPE_2D;
		view_info.format                      = surface_format.format;
		view_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		view_info.subresourceRange.levelCount = 1;
		view_info.subresourceRange.layerCount = 1;
		check(vkCreateImageView(device, &view_info, nullptr, &window.views[i]), "vkCreateImageView");
		window.render_finished[i] = create_semaphore();
	}
	window.image_count    = count;
	window.is_out_of_date = false;
	Log::logger(Log::LogLevel::Debug,
		"Vulkan swapchain: {}*{}, {} images",
		window.extent.width,
		window.extent.height,
		count);
}

void recreate_swapchain(Window& window, uint32_t width, uint32_t height) {
	// Resizes are rare (expand/collapse), so a full idle wait keeps this simple.
	vkDeviceWaitIdle(device);
	create_swapchain(window, width, height);
}

void init_device(VkSurfaceKHR vk_surface) {
	const auto choice{pick_device(instance, vk_surface)};
	if(!choice) {
		GpuSelect::fall_back_to_gles("No Vulkan 1.3 device with VK_EXT_descriptor_buffer can present to this Wayland surface");
	}
	physical_device = choice->device_;
	queue_family    = choice->queue_family_;

	VkPhysicalDeviceDriverProperties driver{};
	driver.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
	VkPhysicalDeviceProperties2 properties{};
	properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
	properties.pNext = &driver;
	vkGetPhysicalDeviceProperties2(physical_device, &properties);
	is_nvidia_driver = driver.driverID == VK_DRIVER_ID_NVIDIA_PROPRIETARY;
	Log::logger(Log::LogLevel::Debug,
		R"_(Vulkan device="{}", driver="{} {}")_",
		properties.properties.deviceName,
		driver.driverName,
		driver.driverInfo);
	if(properties.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) {
		Log::logger(Log::LogLevel::Warning,
			"Using software rendering; check the GPU driver if CPU or RAM usage is high");
	}

	create_device();
}

// Driver probing. Loading Vulkan in this process would map every installed ICD
// (and its shader compiler) for the process lifetime, so each candidate is
// tried in a short-lived child, like EglVendor.

optional<Uuid> query_device() {
	auto* const display{wl_display_connect(nullptr)};
	if(!display) {
		return nullopt;
	}
	auto* const compositor{DriverProbe::bind_compositor(display)};
	auto* const surface{compositor ? wl_compositor_create_surface(compositor) : nullptr};
	if(!surface) {
		return nullopt;
	}
	const auto probe_instance{create_instance(true)};
	if(!probe_instance) {
		return nullopt;
	}
	const auto probe_surface{create_surface(probe_instance, display, surface)};
	if(!probe_surface) {
		return nullopt;
	}
	const auto choice{pick_device(probe_instance, probe_surface)};
	if(!choice) {
		return nullopt;
	}
	VkPhysicalDeviceIDProperties id{};
	id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
	VkPhysicalDeviceProperties2 properties{};
	properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
	properties.pNext = &id;
	vkGetPhysicalDeviceProperties2(choice->device_, &properties);
	Uuid result{};
	ranges::copy(id.deviceUUID, result.begin());
	return result;
}

bool query(span<byte> out) {
	const auto uuid{query_device()};
	if(uuid)
		memcpy(out.data(), uuid->data(), uuid->size());
	return uuid.has_value();
}

}

namespace GpuSurface {

Backend get_backend() {
	return Backend::Vulkan;
}

void select_driver() {
	constexpr array k_loader_overrides{
		k_driver_files_env,
		"VK_ICD_FILENAMES",
		"VK_ADD_DRIVER_FILES",
		"VK_LOADER_DRIVERS_SELECT",
		"VK_LOADER_DRIVERS_DISABLE",
	};
	const auto* auto_select{getenv("TIDE_VK_AUTO_DRIVER")};
	if((auto_select && string_view(auto_select) == "0") || !getenv("WAYLAND_DISPLAY") || getuid() != geteuid() ||
		getgid() != getegid() || ranges::any_of(k_loader_overrides, [](const char* name) { return getenv(name); })) {
		return;
	}
	const auto file{DriverProbe::select({
		.env               = k_driver_files_env,
		.directories       = {"/etc/vulkan/icd.d", "/usr/local/share/vulkan/icd.d", "/usr/share/vulkan/icd.d"},
		.probe_timeout     = k_probe_timeout,
		.selection_timeout = k_selection_timeout,
		.query             = query,
		.result_size       = sizeof(Uuid),
	})};
	if(file && setenv(k_driver_files_env, file->c_str(), 0) == 0)
		Log::logger(Log::LogLevel::Debug, R"_(Selected Vulkan driver file="{}")_", *file);
	// An unrecognized setup keeps the loader's normal driver discovery.
}

Window* create_window(wl_display* display, wl_surface* surface, uint32_t buffer_width, uint32_t buffer_height) {
	const bool is_first{!device};
	if(is_first)
		instance = create_instance(false);

	auto window{make_unique<Window>()};
	window->vk_surface = create_surface(instance, display, surface);
	if(!window->vk_surface) {
		if(is_first)
			GpuSelect::fall_back_to_gles("vkCreateWaylandSurfaceKHR failed");
		Log::fatal("vkCreateWaylandSurfaceKHR failed");
	}

	if(is_first) {
		init_device(window->vk_surface);
		choose_surface_properties(window->vk_surface);
	} else {
		VkBool32 can_present{VK_FALSE};
		check(vkGetPhysicalDeviceSurfaceSupportKHR(physical_device, queue_family, window->vk_surface, &can_present),
			"vkGetPhysicalDeviceSurfaceSupportKHR");
		if(!can_present) {
			Log::fatal("The Vulkan device cannot present to another Wayland surface");
		}
	}

	for(uint32_t i{}; i < k_frames_in_flight; ++i) {
		window->acquire_semaphores[i] = create_semaphore();
		VkFenceCreateInfo fence_info{};
		fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
		check(vkCreateFence(device, &fence_info, nullptr, &window->frame_fences[i]), "vkCreateFence");
	}
	create_swapchain(*window, buffer_width, buffer_height);
	return window.release();
}

void destroy_window(Window* window) {
	if(!window)
		return;
	vkDeviceWaitIdle(device);
	destroy_swapchain_resources(*window);
	vkDestroySwapchainKHR(device, window->swapchain, nullptr);
	for(uint32_t i{}; i < k_frames_in_flight; ++i) {
		vkDestroySemaphore(device, window->acquire_semaphores[i], nullptr);
		vkDestroyFence(device, window->frame_fences[i], nullptr);
	}
	vkDestroySurfaceKHR(instance, window->vk_surface, nullptr);
	delete window;
}

void resize(Window&, uint32_t, uint32_t) {
	// The swapchain follows the size passed to acquire, so it always matches the frame being drawn.
}

sg_environment get_environment() {
	sg_environment result{};
	result.defaults.color_format     = sg_format;
	result.defaults.depth_format     = SG_PIXELFORMAT_NONE;
	result.defaults.sample_count     = 1;
	result.vulkan.instance           = instance;
	result.vulkan.physical_device    = physical_device;
	result.vulkan.device             = device;
	result.vulkan.queue              = queue;
	result.vulkan.queue_family_index = queue_family;
	return result;
}

sg_swapchain acquire(Window& window, uint32_t buffer_width, uint32_t buffer_height) {
	sg_swapchain result{};
	result.invalid = true;
	if(window.is_acquired || buffer_width == 0 || buffer_height == 0) {
		return result;
	}
	if(window.is_out_of_date || window.extent.width != buffer_width || window.extent.height != buffer_height) {
		recreate_swapchain(window, buffer_width, buffer_height);
	}

	window.frame_slot = (window.frame_slot + 1) % k_frames_in_flight;
	if(window.is_fence_pending[window.frame_slot]) {
		check(vkWaitForFences(device, 1, &window.frame_fences[window.frame_slot], VK_TRUE, UINT64_MAX), "vkWaitForFences");
		check(vkResetFences(device, 1, &window.frame_fences[window.frame_slot]), "vkResetFences");
		window.is_fence_pending[window.frame_slot] = false;
	}

	VkResult status{};
	for(int attempt{}; attempt < 2; ++attempt) {
		status = vkAcquireNextImageKHR(device,
			window.swapchain,
			k_acquire_timeout_ns,
			window.acquire_semaphores[window.frame_slot],
			VK_NULL_HANDLE,
			&window.image_index);
		if(status != VK_ERROR_OUT_OF_DATE_KHR) {
			break;
		}
		recreate_swapchain(window, buffer_width, buffer_height);
	}
	if(status == VK_TIMEOUT || status == VK_NOT_READY || status == VK_ERROR_OUT_OF_DATE_KHR) {
		Log::logger(Log::LogLevel::Debug, "Vulkan acquire skipped a frame({})", static_cast<int>(status));
		return result;
	}
	if(status == VK_SUBOPTIMAL_KHR) {
		window.is_out_of_date = true;
	} else {
		check(status, "vkAcquireNextImageKHR");
	}
	window.is_acquired = true;

	result                                   = {};
	result.width                             = static_cast<int>(window.extent.width);
	result.height                            = static_cast<int>(window.extent.height);
	result.sample_count                      = 1;
	result.color_format                      = sg_format;
	result.depth_format                      = SG_PIXELFORMAT_NONE;
	result.vulkan.render_image               = window.images[window.image_index];
	result.vulkan.render_view                = window.views[window.image_index];
	result.vulkan.present_complete_semaphore = window.acquire_semaphores[window.frame_slot];
	result.vulkan.render_finished_semaphore  = window.render_finished[window.image_index];
	return result;
}

bool present(Window& window) {
	if(!window.is_acquired) {
		return false;
	}
	window.is_acquired = false;

	// An empty submit's fence covers all earlier work on the queue, including
	// sokol's wait on this slot's acquire semaphore.
	check(vkQueueSubmit(queue, 0, nullptr, window.frame_fences[window.frame_slot]), "vkQueueSubmit");
	window.is_fence_pending[window.frame_slot] = true;

	VkPresentInfoKHR info{};
	info.sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
	info.waitSemaphoreCount = 1;
	info.pWaitSemaphores    = &window.render_finished[window.image_index];
	info.swapchainCount     = 1;
	info.pSwapchains        = &window.swapchain;
	info.pImageIndices      = &window.image_index;
	const auto status{vkQueuePresentKHR(queue, &info)};
	if(status == VK_ERROR_OUT_OF_DATE_KHR) {
		window.is_out_of_date = true;
		return false;
	}
	if(status == VK_SUBOPTIMAL_KHR) {
		window.is_out_of_date = true;
		return true;
	}
	check(status, "vkQueuePresentKHR");
	return true;
}

void finish() {
	if(device) {
		vkDeviceWaitIdle(device);
	}
}

bool is_nvidia() {
	return is_nvidia_driver;
}

void shutdown() {
	if(device) {
		vkDeviceWaitIdle(device);
		vkDestroyDevice(device, nullptr);
		device = VK_NULL_HANDLE;
	}
	if(instance) {
		vkDestroyInstance(instance, nullptr);
		instance = VK_NULL_HANDLE;
	}
}

}
