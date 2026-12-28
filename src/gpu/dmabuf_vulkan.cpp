#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <poll.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "gpu/dmabuf.hpp"
#include "gpu/gpu_surface.hpp"
#include "utils/log.hpp"

using namespace std;

namespace {

constexpr uint32_t k_downscale_spirv[]{
#include "gpu/shaders/downscale.comp.h"
};
constexpr uint32_t k_group_size{8}; // local_size in the shader
constexpr int      k_fence_timeout_ms{100};

constexpr array<VkImageAspectFlagBits, 4> k_plane_aspects{
	VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT,
	VK_IMAGE_ASPECT_MEMORY_PLANE_1_BIT_EXT,
	VK_IMAGE_ASPECT_MEMORY_PLANE_2_BIT_EXT,
	VK_IMAGE_ASPECT_MEMORY_PLANE_3_BIT_EXT,
};

// The buffer is sampled here and rendered to by the compositor.
constexpr VkImageUsageFlags k_usage{VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};

struct Extent {
	int32_t width{};
	int32_t height{};
};

struct PixelFormat {
	uint32_t           drm{};
	VkFormat           vulkan{};
	VkComponentSwizzle alpha{};
};

constexpr array<PixelFormat, 4> k_formats{{
	{.drm = 0x34325241, .vulkan = VK_FORMAT_B8G8R8A8_UNORM, .alpha = VK_COMPONENT_SWIZZLE_IDENTITY}, // AR24
	{.drm = 0x34324241, .vulkan = VK_FORMAT_R8G8B8A8_UNORM, .alpha = VK_COMPONENT_SWIZZLE_IDENTITY}, // AB24
	{.drm = 0x34325258, .vulkan = VK_FORMAT_B8G8R8A8_UNORM, .alpha = VK_COMPONENT_SWIZZLE_ONE},      // XR24
	{.drm = 0x34324258, .vulkan = VK_FORMAT_R8G8B8A8_UNORM, .alpha = VK_COMPONENT_SWIZZLE_ONE},      // XB24
}};

VkPhysicalDevice physical_device{};
VkDevice         device{};
VkQueue          queue{};
uint32_t         queue_family{};

PFN_vkGetMemoryFdKHR                         get_memory_fd{};
PFN_vkGetImageDrmFormatModifierPropertiesEXT get_modifier{};

// Made once by init.
VkDescriptorSetLayout set_layout{};
VkPipelineLayout      pipeline_layout{};
VkPipeline            pipeline{};

// Made by the first buffer and freed by release.
VkCommandPool    command_pool{};
VkCommandBuffer  commands{};
VkFence          fence{};
VkDescriptorPool descriptor_pool{};
VkDescriptorSet  descriptor_set{};

// The result, mapped for as long as it lives and kept at the largest size asked for.
VkBuffer       result_buffer{};
VkDeviceMemory result_memory{};
const void*    result_data{};
VkDeviceSize   result_size{};

optional<uint32_t> find_memory_type(uint32_t allowed, VkMemoryPropertyFlags wanted) {
	VkPhysicalDeviceMemoryProperties memory{};
	vkGetPhysicalDeviceMemoryProperties(physical_device, &memory);
	for(uint32_t i{}; i < memory.memoryTypeCount; ++i)
		if((allowed & 1U << i) && (memory.memoryTypes[i].propertyFlags & wanted) == wanted)
			return i;
	return nullopt;
}

bool create_pipeline() {
	const array<VkDescriptorSetLayoutBinding, 2> bindings{{
		{.binding               = 0,
			.descriptorType     = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
			.descriptorCount    = 1,
			.stageFlags         = VK_SHADER_STAGE_COMPUTE_BIT,
			.pImmutableSamplers = nullptr},
		{.binding               = 1,
			.descriptorType     = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			.descriptorCount    = 1,
			.stageFlags         = VK_SHADER_STAGE_COMPUTE_BIT,
			.pImmutableSamplers = nullptr},
	}};
	VkDescriptorSetLayoutCreateInfo              set_info{};
	set_info.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	set_info.bindingCount = static_cast<uint32_t>(bindings.size());
	set_info.pBindings    = bindings.data();
	if(vkCreateDescriptorSetLayout(device, &set_info, nullptr, &set_layout) != VK_SUCCESS)
		return false;

	const VkPushConstantRange constants{.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .offset = 0, .size = sizeof(Extent)};
	VkPipelineLayoutCreateInfo layout_info{};
	layout_info.sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	layout_info.setLayoutCount         = 1;
	layout_info.pSetLayouts            = &set_layout;
	layout_info.pushConstantRangeCount = 1;
	layout_info.pPushConstantRanges    = &constants;
	if(vkCreatePipelineLayout(device, &layout_info, nullptr, &pipeline_layout) != VK_SUCCESS)
		return false;

	VkShaderModuleCreateInfo module_info{};
	module_info.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
	module_info.codeSize = sizeof(k_downscale_spirv);
	module_info.pCode    = k_downscale_spirv;
	VkShaderModule shader{};
	if(vkCreateShaderModule(device, &module_info, nullptr, &shader) != VK_SUCCESS)
		return false;

	VkComputePipelineCreateInfo info{};
	info.sType        = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
	info.stage.sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	info.stage.stage  = VK_SHADER_STAGE_COMPUTE_BIT;
	info.stage.module = shader;
	info.stage.pName  = "main";
	info.layout       = pipeline_layout;
	const VkResult status{vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline)};
	vkDestroyShaderModule(device, shader, nullptr);
	return status == VK_SUCCESS;
}

bool ensure_commands() {
	if(descriptor_set)
		return true;

	VkCommandPoolCreateInfo pool_info{};
	pool_info.sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
	pool_info.flags            = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	pool_info.queueFamilyIndex = queue_family;
	if(vkCreateCommandPool(device, &pool_info, nullptr, &command_pool) != VK_SUCCESS)
		return false;
	VkCommandBufferAllocateInfo commands_info{};
	commands_info.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
	commands_info.commandPool        = command_pool;
	commands_info.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	commands_info.commandBufferCount = 1;
	if(vkAllocateCommandBuffers(device, &commands_info, &commands) != VK_SUCCESS)
		return false;
	VkFenceCreateInfo fence_info{};
	fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
	if(vkCreateFence(device, &fence_info, nullptr, &fence) != VK_SUCCESS)
		return false;

	constexpr array<VkDescriptorPoolSize, 2> k_sizes{{
		{.type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .descriptorCount = 1},
		{.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1},
	}};
	VkDescriptorPoolCreateInfo               descriptors_info{};
	descriptors_info.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	descriptors_info.maxSets       = 1;
	descriptors_info.poolSizeCount = static_cast<uint32_t>(k_sizes.size());
	descriptors_info.pPoolSizes    = k_sizes.data();
	if(vkCreateDescriptorPool(device, &descriptors_info, nullptr, &descriptor_pool) != VK_SUCCESS)
		return false;
	VkDescriptorSetAllocateInfo set_info{};
	set_info.sType              = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
	set_info.descriptorPool     = descriptor_pool;
	set_info.descriptorSetCount = 1;
	set_info.pSetLayouts        = &set_layout;
	return vkAllocateDescriptorSets(device, &set_info, &descriptor_set) == VK_SUCCESS;
}

void release_result() {
	vkDestroyBuffer(device, exchange(result_buffer, {}), nullptr);
	vkFreeMemory(device, exchange(result_memory, {}), nullptr); // also unmaps
	result_data = nullptr;
	result_size = 0;
}

bool ensure_result(VkDeviceSize size) {
	if(size <= result_size)
		return true;
	release_result();

	VkBufferCreateInfo info{};
	info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	info.size  = size;
	info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
	if(vkCreateBuffer(device, &info, nullptr, &result_buffer) != VK_SUCCESS)
		return false;
	VkMemoryRequirements requirements{};
	vkGetBufferMemoryRequirements(device, result_buffer, &requirements);
	// Reading uncached memory is slow, but every device has some that is at least coherent.
	constexpr VkMemoryPropertyFlags k_coherent{
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT};
	auto type{find_memory_type(requirements.memoryTypeBits, k_coherent | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)};
	if(!type)
		type = find_memory_type(requirements.memoryTypeBits, k_coherent);
	if(!type)
		return false;

	VkMemoryAllocateInfo memory_info{};
	memory_info.sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
	memory_info.allocationSize  = requirements.size;
	memory_info.memoryTypeIndex = *type;
	void* data{};
	if(vkAllocateMemory(device, &memory_info, nullptr, &result_memory) != VK_SUCCESS ||
		vkBindBufferMemory(device, result_buffer, result_memory, 0) != VK_SUCCESS ||
		vkMapMemory(device, result_memory, 0, VK_WHOLE_SIZE, 0, &data) != VK_SUCCESS)
		return false;
	result_data = data;
	result_size = size;
	return true;
}

// Records with `record` and waits until the GPU has run it.
template<typename Record>
bool run(Record&& record) {
	VkCommandBufferBeginInfo begin{};
	begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	if(vkBeginCommandBuffer(commands, &begin) != VK_SUCCESS)
		return false;
	record();
	if(vkEndCommandBuffer(commands) != VK_SUCCESS)
		return false;
	VkSubmitInfo submit{};
	submit.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	submit.commandBufferCount = 1;
	submit.pCommandBuffers    = &commands;
	return vkQueueSubmit(queue, 1, &submit, fence) == VK_SUCCESS &&
		vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS &&
		vkResetFences(device, 1, &fence) == VK_SUCCESS;
}

struct Transition {
	VkImageLayout from{};
	VkImageLayout to{};
	uint32_t      from_family{};
	uint32_t      to_family{};
};

void transition(VkImage image, const Transition& t) {
	VkImageMemoryBarrier2 barrier{};
	barrier.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
	barrier.srcStageMask        = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
	barrier.dstStageMask        = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
	barrier.dstAccessMask       = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
	barrier.oldLayout           = t.from;
	barrier.newLayout           = t.to;
	barrier.srcQueueFamilyIndex = t.from_family;
	barrier.dstQueueFamilyIndex = t.to_family;
	barrier.image               = image;
	barrier.subresourceRange    = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	VkDependencyInfo dependency{};
	dependency.sType                   = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
	dependency.imageMemoryBarrierCount = 1;
	dependency.pImageMemoryBarriers    = &barrier;
	vkCmdPipelineBarrier2(commands, &dependency);
}

vector<VkDrmFormatModifierPropertiesEXT> get_modifiers(VkFormat format) {
	VkDrmFormatModifierPropertiesListEXT list{};
	list.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;
	VkFormatProperties2 properties{};
	properties.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
	properties.pNext = &list;
	vkGetPhysicalDeviceFormatProperties2(physical_device, format, &properties);
	vector<VkDrmFormatModifierPropertiesEXT> result(list.drmFormatModifierCount);
	list.pDrmFormatModifierProperties = result.data();
	vkGetPhysicalDeviceFormatProperties2(physical_device, format, &properties);
	return result;
}

bool can_export(VkFormat format, uint64_t modifier, uint32_t width, uint32_t height) {
	VkPhysicalDeviceImageDrmFormatModifierInfoEXT modifier_info{};
	modifier_info.sType             = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT;
	modifier_info.drmFormatModifier = modifier;
	VkPhysicalDeviceExternalImageFormatInfo external{};
	external.sType      = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO;
	external.pNext      = &modifier_info;
	external.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
	VkPhysicalDeviceImageFormatInfo2 info{};
	info.sType  = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2;
	info.pNext  = &external;
	info.format = format;
	info.type   = VK_IMAGE_TYPE_2D;
	info.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
	info.usage  = k_usage;

	VkExternalImageFormatProperties external_properties{};
	external_properties.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES;
	VkImageFormatProperties2 properties{};
	properties.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
	properties.pNext = &external_properties;
	if(vkGetPhysicalDeviceImageFormatProperties2(physical_device, &info, &properties) != VK_SUCCESS)
		return false;
	const VkExtent3D largest{properties.imageFormatProperties.maxExtent};
	return width <= largest.width && height <= largest.height &&
		(external_properties.externalMemoryProperties.externalMemoryFeatures &
			VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT);
}

}

namespace Dmabuf {

struct Buffer {
	Layout         layout{};
	int            fd{-1}; // all planes lie in it
	VkImage        image{};
	VkDeviceMemory memory{};
	VkImageView    view{};

	Buffer() = default;

	Buffer(const Buffer&) = delete;

	Buffer& operator=(const Buffer&) = delete;

	~Buffer() {
		vkDestroyImageView(device, view, nullptr);
		vkDestroyImage(device, image, nullptr);
		vkFreeMemory(device, memory, nullptr);
		if(fd != -1)
			close(fd);
	}
};

void init() {
	const auto environment{GpuSurface::get_environment().vulkan};
	physical_device = static_cast<VkPhysicalDevice>(const_cast<void*>(environment.physical_device));
	device          = static_cast<VkDevice>(const_cast<void*>(environment.device));
	queue           = static_cast<VkQueue>(const_cast<void*>(environment.queue));
	queue_family    = environment.queue_family_index;

	// Absent unless the device was created with the extensions.
	get_memory_fd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(vkGetDeviceProcAddr(device, "vkGetMemoryFdKHR"));
	get_modifier  = reinterpret_cast<PFN_vkGetImageDrmFormatModifierPropertiesEXT>(
		vkGetDeviceProcAddr(device, "vkGetImageDrmFormatModifierPropertiesEXT"));
	if(!get_memory_fd || !get_modifier)
		return;
	uint32_t count{};
	vkGetPhysicalDeviceQueueFamilyProperties(physical_device, &count, nullptr);
	vector<VkQueueFamilyProperties> families(count);
	vkGetPhysicalDeviceQueueFamilyProperties(physical_device, &count, families.data());
	if(!(families[queue_family].queueFlags & VK_QUEUE_COMPUTE_BIT))
		return;
	if(!create_pipeline()) {
		Log::logger(Log::LogLevel::Warning, "Dmabuf: no scaling pipeline, windows are read back whole");
		shutdown();
	}
}

bool is_supported(dev_t wanted) {
	if(!pipeline)
		return false;
	VkPhysicalDeviceDrmPropertiesEXT drm{};
	drm.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT;
	VkPhysicalDeviceProperties2 properties{};
	properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
	properties.pNext = &drm;
	vkGetPhysicalDeviceProperties2(physical_device, &properties);
	const auto is_wanted{[wanted](VkBool32 exists, int64_t major_id, int64_t minor_id) {
		return exists && major(wanted) == major_id && minor(wanted) == minor_id;
	}};
	return (is_wanted(drm.hasRender, drm.renderMajor, drm.renderMinor) ||
			   is_wanted(drm.hasPrimary, drm.primaryMajor, drm.primaryMinor)) &&
		ensure_commands();
}

Buffer* create(uint32_t width, uint32_t height, uint32_t format, span<const uint64_t> modifiers) {
	const auto pixel_format{ranges::find(k_formats, format, &PixelFormat::drm)};
	if(pixel_format == k_formats.end())
		return nullptr;
	const auto       known{get_modifiers(pixel_format->vulkan)};
	vector<uint64_t> usable{};
	ranges::copy_if(modifiers, back_inserter(usable), [&](uint64_t modifier) {
		const auto it{ranges::find(known, modifier, &VkDrmFormatModifierPropertiesEXT::drmFormatModifier)};
		return it != known.end() && it->drmFormatModifierPlaneCount <= k_plane_aspects.size() &&
			(it->drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) &&
			can_export(pixel_format->vulkan, modifier, width, height);
	});
	if(usable.empty())
		return nullptr;

	auto buffer{make_unique<Buffer>()};

	VkImageDrmFormatModifierListCreateInfoEXT modifier_info{};
	modifier_info.sType                  = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT;
	modifier_info.drmFormatModifierCount = static_cast<uint32_t>(usable.size());
	modifier_info.pDrmFormatModifiers    = usable.data();
	VkExternalMemoryImageCreateInfo external{};
	external.sType       = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
	external.pNext       = &modifier_info;
	external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
	VkImageCreateInfo info{};
	info.sType       = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	info.pNext       = &external;
	info.imageType   = VK_IMAGE_TYPE_2D;
	info.format      = pixel_format->vulkan;
	info.extent      = {width, height, 1};
	info.mipLevels   = 1;
	info.arrayLayers = 1;
	info.samples     = VK_SAMPLE_COUNT_1_BIT;
	info.tiling      = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
	info.usage       = k_usage;
	if(vkCreateImage(device, &info, nullptr, &buffer->image) != VK_SUCCESS)
		return nullptr;

	VkMemoryRequirements requirements{};
	vkGetImageMemoryRequirements(device, buffer->image, &requirements);
	const auto type{find_memory_type(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
	if(!type)
		return nullptr;
	VkMemoryDedicatedAllocateInfo dedicated{};
	dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
	dedicated.image = buffer->image;
	VkExportMemoryAllocateInfo exported{};
	exported.sType       = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
	exported.pNext       = &dedicated;
	exported.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
	VkMemoryAllocateInfo memory_info{};
	memory_info.sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
	memory_info.pNext           = &exported;
	memory_info.allocationSize  = requirements.size;
	memory_info.memoryTypeIndex = *type;
	if(vkAllocateMemory(device, &memory_info, nullptr, &buffer->memory) != VK_SUCCESS ||
		vkBindImageMemory(device, buffer->image, buffer->memory, 0) != VK_SUCCESS)
		return nullptr;

	VkMemoryGetFdInfoKHR fd_info{};
	fd_info.sType      = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
	fd_info.memory     = buffer->memory;
	fd_info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
	VkImageDrmFormatModifierPropertiesEXT modifier{};
	modifier.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT;
	if(get_memory_fd(device, &fd_info, &buffer->fd) != VK_SUCCESS ||
		get_modifier(device, buffer->image, &modifier) != VK_SUCCESS)
		return nullptr;

	Layout& layout{buffer->layout};
	layout.modifier    = modifier.drmFormatModifier;
	layout.plane_count = ranges::find(known, layout.modifier, &VkDrmFormatModifierPropertiesEXT::drmFormatModifier)
							 ->drmFormatModifierPlaneCount;
	for(uint32_t i{}; i < layout.plane_count; ++i) {
		const VkImageSubresource plane{.aspectMask = k_plane_aspects[i], .mipLevel = 0, .arrayLayer = 0};
		VkSubresourceLayout      place{};
		vkGetImageSubresourceLayout(device, buffer->image, &plane, &place);
		layout.planes[i] = {
			.fd     = buffer->fd,
			.offset = static_cast<uint32_t>(place.offset),
			.stride = static_cast<uint32_t>(place.rowPitch),
		};
	}

	VkImageViewCreateInfo view_info{};
	view_info.sType            = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	view_info.image            = buffer->image;
	view_info.viewType         = VK_IMAGE_VIEW_TYPE_2D;
	view_info.format           = pixel_format->vulkan;
	view_info.components.a     = pixel_format->alpha;
	view_info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	if(vkCreateImageView(device, &view_info, nullptr, &buffer->view) != VK_SUCCESS)
		return nullptr;

	// Hands the image over in the layout read_scaled takes it back in.
	const bool is_ready{run([&] {
		transition(buffer->image,
			{.from           = VK_IMAGE_LAYOUT_UNDEFINED,
				.to          = VK_IMAGE_LAYOUT_GENERAL,
				.from_family = queue_family,
				.to_family   = VK_QUEUE_FAMILY_FOREIGN_EXT});
	})};
	return is_ready ? buffer.release() : nullptr;
}

const Layout& get_layout(const Buffer& buffer) {
	return buffer.layout;
}

void destroy(Buffer* buffer) {
	delete buffer;
}

bool read_scaled(const Buffer& buffer, uint32_t width, uint32_t height, span<uint8_t> rgba) {
	static_assert(endian::native == endian::little, "The shader packs red into the lowest byte");
	if(rgba.size() != size_t{width} * height * 4 || !ensure_result(rgba.size()))
		return false;

	// Vulkan ignores the implicit fence of a compositor that reports the frame before the GPU has drawn it.
	pollfd written{.fd = buffer.fd, .events = POLLIN, .revents = 0};
	static_cast<void>(poll(&written, 1, k_fence_timeout_ms));

	const VkDescriptorImageInfo image{
		.sampler     = VK_NULL_HANDLE,
		.imageView   = buffer.view,
		.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	};
	const VkDescriptorBufferInfo   result{.buffer = result_buffer, .offset = 0, .range = VK_WHOLE_SIZE};
	array<VkWriteDescriptorSet, 2> writes{};
	for(uint32_t i{}; i < writes.size(); ++i) {
		writes[i].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[i].dstSet          = descriptor_set;
		writes[i].dstBinding      = i;
		writes[i].descriptorCount = 1;
	}
	writes[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
	writes[0].pImageInfo     = &image;
	writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	writes[1].pBufferInfo    = &result;
	vkUpdateDescriptorSets(device, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);

	const bool is_done{run([&] {
		transition(buffer.image,
			{.from           = VK_IMAGE_LAYOUT_GENERAL,
				.to          = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				.from_family = VK_QUEUE_FAMILY_FOREIGN_EXT,
				.to_family   = queue_family});
		const Extent size{.width = static_cast<int32_t>(width), .height = static_cast<int32_t>(height)};
		vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
		vkCmdBindDescriptorSets(commands,
			VK_PIPELINE_BIND_POINT_COMPUTE,
			pipeline_layout,
			0,
			1,
			&descriptor_set,
			0,
			nullptr);
		vkCmdPushConstants(commands, pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(size), &size);
		vkCmdDispatch(commands,
			(width + k_group_size - 1) / k_group_size,
			(height + k_group_size - 1) / k_group_size,
			1);

		VkMemoryBarrier2 barrier{};
		barrier.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
		barrier.srcStageMask  = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		barrier.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
		barrier.dstStageMask  = VK_PIPELINE_STAGE_2_HOST_BIT;
		barrier.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
		VkDependencyInfo dependency{};
		dependency.sType              = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
		dependency.memoryBarrierCount = 1;
		dependency.pMemoryBarriers    = &barrier;
		vkCmdPipelineBarrier2(commands, &dependency);

		transition(buffer.image,
			{.from           = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				.to          = VK_IMAGE_LAYOUT_GENERAL,
				.from_family = queue_family,
				.to_family   = VK_QUEUE_FAMILY_FOREIGN_EXT});
	})};
	if(is_done)
		memcpy(rgba.data(), result_data, rgba.size());
	return is_done;
}

void release() {
	if(!device)
		return;
	release_result();
	vkDestroyDescriptorPool(device, exchange(descriptor_pool, {}), nullptr);
	vkDestroyFence(device, exchange(fence, {}), nullptr);
	vkDestroyCommandPool(device, exchange(command_pool, {}), nullptr);
	descriptor_set = {};
	commands       = {};
}

void shutdown() {
	if(!device)
		return;
	release();
	vkDestroyPipeline(device, exchange(pipeline, {}), nullptr);
	vkDestroyPipelineLayout(device, exchange(pipeline_layout, {}), nullptr);
	vkDestroyDescriptorSetLayout(device, exchange(set_layout, {}), nullptr);
}

}
