#define VK_USE_PLATFORM_ANDROID_KHR 1

#include "vulkan_texture_interop.hpp"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <android/hardware_buffer.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>

#include <algorithm>
#include <cstring>
#include <dlfcn.h>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void require_vk(VkResult result, const char* operation) {
    if (result != VK_SUCCESS) {
        throw std::runtime_error(std::string(operation) + " failed with Vulkan status " + std::to_string(result));
    }
}

bool has_word(const char* words, const char* expected) {
    if (!words || !expected || !*expected) return false;
    const size_t length = std::strlen(expected);
    for (const char* at = words; (at = std::strstr(at, expected)); at += length) {
        if ((at == words || at[-1] == ' ') && (at[length] == '\0' || at[length] == ' ')) return true;
    }
    return false;
}

class AndroidHardwareBufferApi {
public:
    using Allocate = int (*)(const AHardwareBuffer_Desc*, AHardwareBuffer**);
    using Release = void (*)(AHardwareBuffer*);

    AndroidHardwareBufferApi() {
        library_ = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        if (!library_) throw std::runtime_error("Android hardware buffers require Android 8.0 (API 26)");
        allocate = reinterpret_cast<Allocate>(dlsym(library_, "AHardwareBuffer_allocate"));
        release = reinterpret_cast<Release>(dlsym(library_, "AHardwareBuffer_release"));
        if (!allocate || !release) {
            dlclose(library_);
            library_ = nullptr;
            throw std::runtime_error("Android hardware buffers require Android 8.0 (API 26)");
        }
    }

    ~AndroidHardwareBufferApi() {
        if (library_) dlclose(library_);
    }

    Allocate allocate{};
    Release release{};

private:
    void* library_{};
};

struct DeviceChoice {
    VkPhysicalDevice physical{};
    uint32_t queue_family{};
    std::vector<const char*> extensions;
    std::string name;
};

bool extension_available(const std::vector<VkExtensionProperties>& extensions, const char* name) {
    return std::any_of(extensions.begin(), extensions.end(), [name](const VkExtensionProperties& item) {
        return std::strcmp(item.extensionName, name) == 0;
    });
}

DeviceChoice choose_device(VkInstance instance, VkFormat source_format) {
    uint32_t count = 0;
    require_vk(vkEnumeratePhysicalDevices(instance, &count, nullptr), "enumerate Vulkan physical devices");
    if (!count) throw std::runtime_error("the device exposes no Vulkan physical device");
    std::vector<VkPhysicalDevice> devices(count);
    require_vk(vkEnumeratePhysicalDevices(instance, &count, devices.data()), "enumerate Vulkan physical devices");

    std::string rejection = "no Vulkan device supports this BC format as a blit source";
    for (VkPhysicalDevice physical : devices) {
        VkPhysicalDeviceProperties properties{};
        VkPhysicalDeviceFeatures features{};
        vkGetPhysicalDeviceProperties(physical, &properties);
        vkGetPhysicalDeviceFeatures(physical, &features);
        if (!features.textureCompressionBC) {
            rejection = std::string(properties.deviceName) + " does not expose textureCompressionBC";
            continue;
        }

        VkFormatProperties source_properties{};
        VkFormatProperties destination_properties{};
        vkGetPhysicalDeviceFormatProperties(physical, source_format, &source_properties);
        vkGetPhysicalDeviceFormatProperties(physical, VK_FORMAT_R8G8B8A8_UNORM, &destination_properties);
        if (!(source_properties.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) {
            rejection = std::string(properties.deviceName) + " does not expose VK_FORMAT_FEATURE_BLIT_SRC_BIT for BC";
            continue;
        }
        if (!(destination_properties.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
            rejection = std::string(properties.deviceName) + " does not expose RGBA8 blit destinations";
            continue;
        }

        uint32_t extension_count = 0;
        require_vk(
            vkEnumerateDeviceExtensionProperties(physical, nullptr, &extension_count, nullptr),
            "enumerate Vulkan device extensions"
        );
        std::vector<VkExtensionProperties> available(extension_count);
        require_vk(
            vkEnumerateDeviceExtensionProperties(physical, nullptr, &extension_count, available.data()),
            "enumerate Vulkan device extensions"
        );
        if (!extension_available(available, VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME)) {
            rejection = std::string(properties.deviceName) + " lacks VK_ANDROID_external_memory_android_hardware_buffer";
            continue;
        }
        if (!extension_available(available, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME)) {
            rejection = std::string(properties.deviceName) + " lacks VK_EXT_queue_family_foreign";
            continue;
        }

        uint32_t queue_count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &queue_count, nullptr);
        std::vector<VkQueueFamilyProperties> queues(queue_count);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &queue_count, queues.data());
        auto queue = std::find_if(queues.begin(), queues.end(), [](const VkQueueFamilyProperties& candidate) {
            return candidate.queueCount && (candidate.queueFlags & VK_QUEUE_GRAPHICS_BIT);
        });
        if (queue == queues.end()) {
            rejection = std::string(properties.deviceName) + " has no Vulkan graphics queue";
            continue;
        }

        DeviceChoice choice;
        choice.physical = physical;
        choice.queue_family = uint32_t(queue - queues.begin());
        choice.name = properties.deviceName;
        choice.extensions.push_back(VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME);
        choice.extensions.push_back(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
        // Vulkan 1.0 implementations expose the dependencies separately. Add
        // every advertised dependency; on Vulkan 1.1 they are core aliases.
        constexpr const char* dependencies[] = {
            VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
            VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME,
            VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME,
            VK_KHR_BIND_MEMORY_2_EXTENSION_NAME,
            VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME,
        };
        for (const char* dependency : dependencies) {
            if (extension_available(available, dependency)) choice.extensions.push_back(dependency);
        }
        return choice;
    }
    throw std::runtime_error(rejection);
}

uint32_t find_memory_type(
    VkPhysicalDevice physical,
    uint32_t allowed_bits,
    VkMemoryPropertyFlags required,
    VkMemoryPropertyFlags preferred = 0
) {
    VkPhysicalDeviceMemoryProperties properties{};
    vkGetPhysicalDeviceMemoryProperties(physical, &properties);
    uint32_t fallback = UINT32_MAX;
    for (uint32_t index = 0; index < properties.memoryTypeCount; ++index) {
        if (!(allowed_bits & (1u << index))) continue;
        const VkMemoryPropertyFlags flags = properties.memoryTypes[index].propertyFlags;
        if ((flags & required) != required) continue;
        if ((flags & preferred) == preferred) return index;
        if (fallback == UINT32_MAX) fallback = index;
    }
    if (fallback == UINT32_MAX) throw std::runtime_error("no compatible Vulkan memory type is available");
    return fallback;
}

struct VulkanResources {
    VkInstance instance{};
    VkDevice device{};
    VkCommandPool command_pool{};
    VkBuffer staging{};
    VkDeviceMemory staging_memory{};
    VkImage source{};
    VkDeviceMemory source_memory{};
    VkImage output{};
    VkDeviceMemory output_memory{};
    AHardwareBuffer* hardware_buffer{};
    AndroidHardwareBufferApi* hardware_api{};

    ~VulkanResources() {
        if (device) vkDeviceWaitIdle(device);
        if (device && output) vkDestroyImage(device, output, nullptr);
        if (device && output_memory) vkFreeMemory(device, output_memory, nullptr);
        if (device && source) vkDestroyImage(device, source, nullptr);
        if (device && source_memory) vkFreeMemory(device, source_memory, nullptr);
        if (device && staging) vkDestroyBuffer(device, staging, nullptr);
        if (device && staging_memory) vkFreeMemory(device, staging_memory, nullptr);
        if (device && command_pool) vkDestroyCommandPool(device, command_pool, nullptr);
        if (device) vkDestroyDevice(device, nullptr);
        if (instance) vkDestroyInstance(instance, nullptr);
        if (hardware_buffer && hardware_api) hardware_api->release(hardware_buffer);
    }
};

VkDeviceMemory allocate_for_image(
    VkDevice device,
    VkPhysicalDevice physical,
    VkImage image,
    VkMemoryPropertyFlags preferred
) {
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(device, image, &requirements);
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = find_memory_type(physical, requirements.memoryTypeBits, 0, preferred);
    VkDeviceMemory memory{};
    require_vk(vkAllocateMemory(device, &allocation, nullptr, &memory), "allocate Vulkan image memory");
    try {
        require_vk(vkBindImageMemory(device, image, memory, 0), "bind Vulkan image memory");
    } catch (...) {
        vkFreeMemory(device, memory, nullptr);
        throw;
    }
    return memory;
}

std::string egl_error() {
    return "0x" + std::to_string(uint32_t(eglGetError()));
}

void bind_hardware_buffer_to_gl(uint32_t texture, AHardwareBuffer* buffer) {
    const EGLDisplay display = eglGetCurrentDisplay();
    if (display == EGL_NO_DISPLAY) throw std::runtime_error("no EGL display is current on the render thread");
    const char* egl_extensions = eglQueryString(display, EGL_EXTENSIONS);
    if (!has_word(egl_extensions, "EGL_ANDROID_get_native_client_buffer") ||
        !has_word(egl_extensions, "EGL_ANDROID_image_native_buffer") ||
        !has_word(egl_extensions, "EGL_KHR_image_base")) {
        throw std::runtime_error("the current EGL display lacks Android native-buffer image support");
    }
    const char* gl_extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    if (!has_word(gl_extensions, "GL_OES_EGL_image")) {
        throw std::runtime_error("the current GLES context lacks GL_OES_EGL_image");
    }

    auto get_client_buffer = reinterpret_cast<PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC>(
        eglGetProcAddress("eglGetNativeClientBufferANDROID")
    );
    auto create_image = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
    auto destroy_image = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
    auto image_target = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
        eglGetProcAddress("glEGLImageTargetTexture2DOES")
    );
    if (!get_client_buffer || !create_image || !destroy_image || !image_target) {
        throw std::runtime_error("the EGL/GLES native-buffer entry points are unavailable");
    }

    EGLClientBuffer client_buffer = get_client_buffer(buffer);
    if (!client_buffer) throw std::runtime_error("eglGetNativeClientBufferANDROID returned no client buffer");
    const EGLint attributes[] = {EGL_NONE};
    EGLImageKHR image = create_image(
        display,
        EGL_NO_CONTEXT,
        EGL_NATIVE_BUFFER_ANDROID,
        client_buffer,
        attributes
    );
    if (image == EGL_NO_IMAGE_KHR) {
        throw std::runtime_error("eglCreateImageKHR(native buffer) failed with EGL error " + egl_error());
    }
    glBindTexture(GL_TEXTURE_2D, texture);
    while (glGetError() != GL_NO_ERROR) {}
    image_target(GL_TEXTURE_2D, image);
    const GLenum gl_error = glGetError();
    destroy_image(display, image);
    if (gl_error != GL_NO_ERROR) {
        throw std::runtime_error(
            "glEGLImageTargetTexture2DOES failed with GL error " + std::to_string(uint32_t(gl_error))
        );
    }
}

}  // namespace

std::string upload_bc_to_current_gl(
    uint32_t gl_texture,
    uint32_t vk_format_value,
    uint32_t width,
    uint32_t height,
    const std::vector<uint8_t>& payload
) {
    if (!gl_texture || !width || !height) throw std::runtime_error("invalid Vulkan interop texture request");
    const VkFormat source_format = VkFormat(vk_format_value);
    size_t bytes_per_block = 0;
    const char* bc_name = nullptr;
    switch (source_format) {
        case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: bytes_per_block = 8; bc_name = "BC1"; break;
        case VK_FORMAT_BC2_UNORM_BLOCK: bytes_per_block = 16; bc_name = "BC2"; break;
        case VK_FORMAT_BC3_UNORM_BLOCK: bytes_per_block = 16; bc_name = "BC3"; break;
        default: throw std::runtime_error("the experimental bridge accepts only BC1/BC2/BC3");
    }
    const uint64_t expected = ((uint64_t(width) + 3) / 4) * ((uint64_t(height) + 3) / 4) * bytes_per_block;
    if (expected != payload.size()) throw std::runtime_error("the DDS BC base-level byte count is invalid");

    AndroidHardwareBufferApi hardware_api;
    VulkanResources resources;
    resources.hardware_api = &hardware_api;

    VkApplicationInfo application{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    application.pApplicationName = "Texture Lab Vulkan interop";
    application.applicationVersion = 1;
    application.pEngineName = "Texture Lab";
    application.engineVersion = 1;
    application.apiVersion = VK_API_VERSION_1_0;
    VkInstanceCreateInfo instance_info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    instance_info.pApplicationInfo = &application;
    require_vk(vkCreateInstance(&instance_info, nullptr, &resources.instance), "create Vulkan instance");

    const DeviceChoice choice = choose_device(resources.instance, source_format);
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queue_info.queueFamilyIndex = choice.queue_family;
    queue_info.queueCount = 1;
    queue_info.pQueuePriorities = &priority;
    VkDeviceCreateInfo device_info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    device_info.queueCreateInfoCount = 1;
    device_info.pQueueCreateInfos = &queue_info;
    device_info.enabledExtensionCount = uint32_t(choice.extensions.size());
    device_info.ppEnabledExtensionNames = choice.extensions.data();
    VkPhysicalDeviceFeatures enabled_features{};
    enabled_features.textureCompressionBC = VK_TRUE;
    device_info.pEnabledFeatures = &enabled_features;
    require_vk(vkCreateDevice(choice.physical, &device_info, nullptr, &resources.device), "create Vulkan device");
    VkQueue queue{};
    vkGetDeviceQueue(resources.device, choice.queue_family, 0, &queue);

    AHardwareBuffer_Desc hardware_desc{};
    hardware_desc.width = width;
    hardware_desc.height = height;
    hardware_desc.layers = 1;
    hardware_desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    hardware_desc.usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT;
    const int allocation_status = hardware_api.allocate(&hardware_desc, &resources.hardware_buffer);
    if (allocation_status || !resources.hardware_buffer) {
        throw std::runtime_error("AHardwareBuffer_allocate(RGBA8) failed with status " + std::to_string(allocation_status));
    }

    VkExternalMemoryImageCreateInfo external_image{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    external_image.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
    VkImageCreateInfo output_info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    output_info.pNext = &external_image;
    output_info.imageType = VK_IMAGE_TYPE_2D;
    output_info.format = VK_FORMAT_R8G8B8A8_UNORM;
    output_info.extent = {width, height, 1};
    output_info.mipLevels = 1;
    output_info.arrayLayers = 1;
    output_info.samples = VK_SAMPLE_COUNT_1_BIT;
    output_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    output_info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    output_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    output_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    require_vk(vkCreateImage(resources.device, &output_info, nullptr, &resources.output), "create AHardwareBuffer image");

    auto get_hardware_properties = reinterpret_cast<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>(
        vkGetDeviceProcAddr(resources.device, "vkGetAndroidHardwareBufferPropertiesANDROID")
    );
    if (!get_hardware_properties) {
        throw std::runtime_error("vkGetAndroidHardwareBufferPropertiesANDROID is unavailable");
    }
    VkAndroidHardwareBufferPropertiesANDROID hardware_properties{
        VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID
    };
    require_vk(
        get_hardware_properties(resources.device, resources.hardware_buffer, &hardware_properties),
        "query Android hardware-buffer Vulkan properties"
    );
    VkImportAndroidHardwareBufferInfoANDROID import_info{
        VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID
    };
    import_info.buffer = resources.hardware_buffer;
    VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicated.pNext = &import_info;
    dedicated.image = resources.output;
    VkMemoryAllocateInfo output_allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    output_allocation.pNext = &dedicated;
    output_allocation.allocationSize = hardware_properties.allocationSize;
    output_allocation.memoryTypeIndex = find_memory_type(
        choice.physical,
        hardware_properties.memoryTypeBits,
        0,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT
    );
    require_vk(
        vkAllocateMemory(resources.device, &output_allocation, nullptr, &resources.output_memory),
        "import Android hardware buffer into Vulkan"
    );
    require_vk(
        vkBindImageMemory(resources.device, resources.output, resources.output_memory, 0),
        "bind imported Android hardware-buffer memory"
    );

    VkImageCreateInfo source_info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    source_info.imageType = VK_IMAGE_TYPE_2D;
    source_info.format = source_format;
    source_info.extent = {width, height, 1};
    source_info.mipLevels = 1;
    source_info.arrayLayers = 1;
    source_info.samples = VK_SAMPLE_COUNT_1_BIT;
    source_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    source_info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    source_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    source_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    require_vk(vkCreateImage(resources.device, &source_info, nullptr, &resources.source), "create Vulkan BC image");
    resources.source_memory = allocate_for_image(
        resources.device,
        choice.physical,
        resources.source,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT
    );

    VkBufferCreateInfo buffer_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer_info.size = VkDeviceSize(payload.size());
    buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    require_vk(vkCreateBuffer(resources.device, &buffer_info, nullptr, &resources.staging), "create Vulkan staging buffer");
    VkMemoryRequirements buffer_requirements{};
    vkGetBufferMemoryRequirements(resources.device, resources.staging, &buffer_requirements);
    const uint32_t staging_type = find_memory_type(
        choice.physical,
        buffer_requirements.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
    );
    VkPhysicalDeviceMemoryProperties memory_properties{};
    vkGetPhysicalDeviceMemoryProperties(choice.physical, &memory_properties);
    VkMemoryAllocateInfo staging_allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    staging_allocation.allocationSize = buffer_requirements.size;
    staging_allocation.memoryTypeIndex = staging_type;
    require_vk(
        vkAllocateMemory(resources.device, &staging_allocation, nullptr, &resources.staging_memory),
        "allocate Vulkan staging memory"
    );
    require_vk(
        vkBindBufferMemory(resources.device, resources.staging, resources.staging_memory, 0),
        "bind Vulkan staging memory"
    );
    void* mapped = nullptr;
    require_vk(
        vkMapMemory(resources.device, resources.staging_memory, 0, payload.size(), 0, &mapped),
        "map Vulkan staging memory"
    );
    std::memcpy(mapped, payload.data(), payload.size());
    if (!(memory_properties.memoryTypes[staging_type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        range.memory = resources.staging_memory;
        range.offset = 0;
        range.size = VK_WHOLE_SIZE;
        require_vk(vkFlushMappedMemoryRanges(resources.device, 1, &range), "flush Vulkan staging memory");
    }
    vkUnmapMemory(resources.device, resources.staging_memory);

    VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool_info.queueFamilyIndex = choice.queue_family;
    pool_info.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    require_vk(vkCreateCommandPool(resources.device, &pool_info, nullptr, &resources.command_pool), "create command pool");
    VkCommandBufferAllocateInfo command_allocation{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    command_allocation.commandPool = resources.command_pool;
    command_allocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    command_allocation.commandBufferCount = 1;
    VkCommandBuffer command{};
    require_vk(
        vkAllocateCommandBuffers(resources.device, &command_allocation, &command),
        "allocate Vulkan command buffer"
    );
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    require_vk(vkBeginCommandBuffer(command, &begin), "begin Vulkan command buffer");

    VkImageMemoryBarrier initial[2]{};
    initial[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    initial[0].srcAccessMask = 0;
    initial[0].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    initial[0].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    initial[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    initial[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    initial[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    initial[0].image = resources.source;
    initial[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    initial[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    initial[1].srcAccessMask = 0;
    initial[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    initial[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    initial[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    initial[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
    initial[1].dstQueueFamilyIndex = choice.queue_family;
    initial[1].image = resources.output;
    initial[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(
        command,
        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        0,
        0,
        nullptr,
        0,
        nullptr,
        2,
        initial
    );

    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {width, height, 1};
    vkCmdCopyBufferToImage(
        command,
        resources.staging,
        resources.source,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        1,
        &copy
    );
    VkImageMemoryBarrier source_ready{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    source_ready.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    source_ready.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    source_ready.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    source_ready.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    source_ready.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    source_ready.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    source_ready.image = resources.source;
    source_ready.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(
        command,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        0,
        0,
        nullptr,
        0,
        nullptr,
        1,
        &source_ready
    );

    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {int32_t(width), int32_t(height), 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[1] = {int32_t(width), int32_t(height), 1};
    vkCmdBlitImage(
        command,
        resources.source,
        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        resources.output,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        1,
        &blit,
        VK_FILTER_NEAREST
    );

    VkImageMemoryBarrier release{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    release.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    release.dstAccessMask = 0;
    release.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    release.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    release.srcQueueFamilyIndex = choice.queue_family;
    release.dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
    release.image = resources.output;
    release.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(
        command,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
        0,
        0,
        nullptr,
        0,
        nullptr,
        1,
        &release
    );
    require_vk(vkEndCommandBuffer(command), "end Vulkan command buffer");
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &command;
    require_vk(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE), "submit Vulkan BC blit");
    require_vk(vkQueueWaitIdle(queue), "wait for Vulkan BC blit");

    bind_hardware_buffer_to_gl(gl_texture, resources.hardware_buffer);
    return std::string("vkCmdBlitImage ") + bc_name + " -> RGBA8 AHardwareBuffer -> EGLImage (" + choice.name + ")";
}
