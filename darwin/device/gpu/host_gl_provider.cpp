// SPDX-License-Identifier: GPL-2.0-or-later

#include "host_gl_provider.hpp"

#include <epoxy/egl.h>
#include <epoxy/gl.h>

// EGL display creation must precede libepoxy's version discovery. The packaged
// provider exports these platform bootstrap entry points directly; all later
// EGL and GL dispatch continues through libepoxy.
#undef eglGetError
extern "C" EGLint eglGetError(void);
#undef eglGetPlatformDisplay
extern "C" EGLDisplay eglGetPlatformDisplay(
    EGLenum platform,
    void* nativeDisplay,
    const EGLAttrib* attributes);
#undef eglGetProcAddress
extern "C" __eglMustCastToProperFunctionPointerType eglGetProcAddress(
    const char* name);
#undef eglQueryString
extern "C" const char* eglQueryString(EGLDisplay display, EGLint name);

extern "C" {
#include <virglrenderer.h>
}

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <cstdlib>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <exception>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace uml::gpu {
namespace {

constexpr EGLenum kClientApi = EGL_OPENGL_API;
constexpr EGLint kRenderableType = EGL_OPENGL_BIT;
#if UML_GPU_SOFTWARE_RENDERER
// The iOS Simulator has no hardware Vulkan device, so its provider is a Mesa
// software rasterizer on the CPU: llvmpipe, which Mesa prefers once software
// rendering is forced, or softpipe where GALLIUM_DRIVER names it (the Gallium
// drivers of dependencies/build-apple-gpu.sh). Mesa's surfaceless platform
// reaches either through its software device.
constexpr const char* kProviderName = "software rasterizer";
constexpr const char* kDriverOverrideVariable = "LIBGL_ALWAYS_SOFTWARE";
constexpr const char* kDriverOverride = "true";
constexpr const char* kProviderMarker =
    "Virgl software rasterizer provider: software\n";
#elif UML_GPU_HAS_VENUS
constexpr const char* kProviderName = "Zink/KosmicKrisp";
constexpr const char* kDriverOverrideVariable = "MESA_LOADER_DRIVER_OVERRIDE";
constexpr const char* kDriverOverride = "zink";
constexpr const char* kProviderMarker =
    "Virgl Zink/KosmicKrisp provider: hardware\n";
#else
// iOS 18 exposes Metal 3 without Metal 4 (KosmicKrisp), so the iOS device
// hardware provider renders Mesa Zink over MoltenVK on Metal 3.
constexpr const char* kProviderName = "Zink/MoltenVK";
constexpr const char* kDriverOverrideVariable = "MESA_LOADER_DRIVER_OVERRIDE";
constexpr const char* kDriverOverride = "zink";
constexpr const char* kProviderMarker =
    "Virgl Zink/MoltenVK provider: hardware\n";
#endif

void reportEglFailure(const char* operation) noexcept
{
    const EGLint error = eglGetError();
    std::fprintf(
        stderr,
        "%s EGL %s failed: 0x%04x\n",
        kProviderName,
        operation,
        static_cast<unsigned int>(error));
    writeGpuDiagnostic("egl-failure",
        std::string(operation) + " error=0x" +
        [] (unsigned int value) {
            constexpr char digits[] = "0123456789abcdef";
            std::string encoded(4, '0');
            for (int i = 3; i >= 0; --i) {
                encoded[static_cast<std::size_t>(i)] = digits[value & 0xfU];
                value >>= 4U;
            }
            return encoded;
        }(static_cast<unsigned int>(error)));
}

// The rendering API an EGL thread is bound to is per-thread state whose
// default is EGL_OPENGL_ES_API, so binding it once where the display is
// created leaves every other thread asking for the wrong client API. vrend
// creates a context's shared sub-context on whichever thread services the
// guest queue, and a GLES request cannot share with this provider's desktop
// contexts: EGL answers EGL_BAD_MATCH. Select the API on each thread that
// reaches EGL instead.
bool bindClientApi() noexcept
{
    if (eglBindAPI(kClientApi) == EGL_TRUE) {
        static std::atomic_bool loggedBindApi {false};
        if (!loggedBindApi.exchange(true, std::memory_order_relaxed))
            writeGpuDiagnostic("egl-bind-api", "EGL_OPENGL_API selected");
        return true;
    }
    reportEglFailure("API binding");
    return false;
}

// Declared here because softwareDevice() installs the callback before its
// implementation appears later in this translation unit.
void installEglDebugCallback(const char* clientExtensions) noexcept;

bool hasExtension(const char* extensions, std::string_view name) noexcept
{
    if (extensions == nullptr)
        return false;
    std::string_view remaining(extensions);
    while (!remaining.empty()) {
        const auto end = remaining.find(' ');
        if (remaining.substr(0, end) == name)
            return true;
        if (end == std::string_view::npos)
            break;
        remaining.remove_prefix(end + 1);
    }
    return false;
}

// The device this provider renders on, named explicitly so that its display is
// its own. EGL keeps one display per platform, native display and attribute
// list, and does not count eglInitialize calls on it: any other client in the
// process that opens the default surfaceless display gets the same display,
// and its eglTerminate would retire it under every guest context. A display
// keyed by an explicit device is one such a client never obtains. Apple hosts
// have no DRM devices, so Mesa's surfaceless platform renders zink on its
// software device, and that is the device to name.
EGLDeviceEXT softwareDevice()
{
    const char* clientExtensions =
        eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
    const bool hasEnumeration =
        hasExtension(clientExtensions, "EGL_EXT_device_enumeration");
    const bool hasExplicitDevice =
        hasExtension(clientExtensions, "EGL_EXT_explicit_device");
    writeGpuDiagnostic("egl-client-extensions",
        std::string("device_enumeration=") +
        (hasEnumeration ? "yes" : "no") + " explicit_device=" +
        (hasExplicitDevice ? "yes" : "no") + " extensions=" +
        (clientExtensions == nullptr ? "(null)" : clientExtensions));
    installEglDebugCallback(clientExtensions);
    if (!hasEnumeration || !hasExplicitDevice) {
        std::fprintf(
            stderr,
            "%s EGL offers no explicit device selection\n",
            kProviderName);
        return EGL_NO_DEVICE_EXT;
    }
    const auto queryDevices = reinterpret_cast<PFNEGLQUERYDEVICESEXTPROC>(
        eglGetProcAddress("eglQueryDevicesEXT"));
    const auto queryDeviceString =
        reinterpret_cast<PFNEGLQUERYDEVICESTRINGEXTPROC>(
            eglGetProcAddress("eglQueryDeviceStringEXT"));
    EGLint count = 0;
    if (queryDevices == nullptr || queryDeviceString == nullptr ||
        queryDevices(0, nullptr, &count) != EGL_TRUE || count <= 0) {
        reportEglFailure("device enumeration");
        return EGL_NO_DEVICE_EXT;
    }
    std::vector<EGLDeviceEXT> devices(static_cast<std::size_t>(count));
    if (queryDevices(count, devices.data(), &count) != EGL_TRUE) {
        reportEglFailure("device enumeration");
        return EGL_NO_DEVICE_EXT;
    }
    devices.resize(static_cast<std::size_t>(std::max(count, 0)));
    writeGpuDiagnostic("egl-device-enumeration",
        "device_count=" + std::to_string(devices.size()));
    std::size_t index = 0;
    for (const auto device : devices) {
        const char* extensions = queryDeviceString(device, EGL_EXTENSIONS);
        if (hasExtension(extensions, "EGL_MESA_device_software")) {
            writeGpuDiagnostic("egl-software-device",
                "selected_index=" + std::to_string(index) +
                " extensions=" + (extensions == nullptr ? "(null)" : extensions));
            return device;
        }
        ++index;
    }
    writeGpuDiagnostic("egl-software-device", "no EGL_MESA_device_software device found");
    std::fprintf(stderr, "%s EGL has no software device\n", kProviderName);
    return EGL_NO_DEVICE_EXT;
}

// EGL_KHR_debug is a client extension, so its callback can be installed
// before eglInitialize. Mesa's stderr diagnostics are not necessarily part of
// the app's bug-report stream; mirror the structured EGL messages into the
// existing GPU probe file instead.
using EglDebugCallback = EGLDEBUGPROCKHR;
using EglDebugMessageControl = PFNEGLDEBUGMESSAGECONTROLKHRPROC;

constexpr EGLint kEglDebugMessageCritical = 0x33B9;
constexpr EGLint kEglDebugMessageError = 0x33BA;
constexpr EGLint kEglDebugMessageWarn = 0x33BB;
constexpr EGLint kEglDebugMessageInfo = 0x33BC;

void EGLAPIENTRY captureEglDebugMessage(
    EGLenum error,
    const char* command,
    EGLint messageType,
    void*,
    void*,
    const char* message) noexcept
{
    try {
        const char* type = "unknown";
        switch (messageType) {
        case kEglDebugMessageCritical: type = "critical"; break;
        case kEglDebugMessageError: type = "error"; break;
        case kEglDebugMessageWarn: type = "warning"; break;
        case kEglDebugMessageInfo: type = "info"; break;
        default: break;
        }
        std::string detail = "type=";
        detail += type;
        detail += " egl_error=0x";
        constexpr char digits[] = "0123456789abcdef";
        for (int shift = 12; shift >= 0; shift -= 4)
            detail.push_back(digits[(error >> shift) & 0xfU]);
        detail += " command=";
        detail += command == nullptr ? "(null)" : command;
        detail += " message=";
        detail += message == nullptr ? "(null)" : message;
        writeGpuDiagnostic("egl-khr-debug", detail);
    } catch (...) {
        // A debug callback must never escape into Mesa or alter EGL behavior.
    }
}

void installEglDebugCallback(const char* clientExtensions) noexcept
{
    if (!hasExtension(clientExtensions, "EGL_KHR_debug")) {
        writeGpuDiagnostic("egl-khr-debug", "extension unavailable");
        return;
    }
    const auto control = reinterpret_cast<EglDebugMessageControl>(
        eglGetProcAddress("eglDebugMessageControlKHR"));
    if (control == nullptr) {
        writeGpuDiagnostic(
            "egl-khr-debug", "extension advertised but entry point unavailable");
        return;
    }
    const EGLAttrib attributes[] {
        kEglDebugMessageCritical, EGL_TRUE,
        kEglDebugMessageError, EGL_TRUE,
        kEglDebugMessageWarn, EGL_TRUE,
        kEglDebugMessageInfo, EGL_TRUE,
        EGL_NONE,
    };
    const EGLint result = control(captureEglDebugMessage, attributes);
    writeGpuDiagnostic(
        "egl-khr-debug",
        "callback registration result=" + std::to_string(result));
}

std::string eglDisplayStrings(EGLDisplay display)
{
    const auto value = [display](EGLint name) {
        const char* text = eglQueryString(display, name);
        return text == nullptr ? std::string("(null)") : std::string(text);
    };
    std::string result = "vendor=" + value(EGL_VENDOR);
    result += " version=" + value(EGL_VERSION);
    result += " client_apis=" + value(EGL_CLIENT_APIS);
    result += " extensions=" + value(EGL_EXTENSIONS);
    return result;
}

std::string glString(GLenum name)
{
    const auto* value = glGetString(name);
    return value == nullptr ? std::string {} :
        std::string(reinterpret_cast<const char*>(value));
}

} // namespace

void writeGpuDiagnostic(const char* stage, const std::string& detail) noexcept
{
    try {
        const char* path = std::getenv("UML_GPU_DIAGNOSTICS_PATH");
        if (path == nullptr || *path == '\0')
            return;
        const int fd = ::open(
            path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
        if (fd < 0)
            return;
        const std::string line = std::string("GPU stage: ") +
            (stage == nullptr ? "unknown" : stage) + "\nGPU detail: " +
            detail + "\n";
        const char* cursor = line.data();
        std::size_t remaining = line.size();
        while (remaining != 0) {
            const ssize_t written = ::write(fd, cursor, remaining);
            if (written > 0) {
                cursor += written;
                remaining -= static_cast<std::size_t>(written);
                continue;
            }
            if (written < 0 && errno == EINTR)
                continue;
            break;
        }
        (void)::close(fd);
    } catch (...) {
        // Diagnostics must never change the renderer's failure path.
    }
}

namespace {

const char* environmentValue(const char* name) noexcept
{
    const char* value = std::getenv(name);
    return value == nullptr || *value == '\0' ? "(unset)" : value;
}

void setDiagnosticEnvironmentDefault(const char* name, const char* value) noexcept
{
    const char* current = std::getenv(name);
    if (current == nullptr || *current == '\0')
        (void)::setenv(name, value, 0);
}

void reportGpuRuntimeEnvironment() noexcept
{
    try {
        // Install diagnostics before the first EGL call can initialize Mesa.
        setDiagnosticEnvironmentDefault("EGL_LOG_LEVEL", "debug");
        setDiagnosticEnvironmentDefault("MESA_DEBUG", "1");
        setDiagnosticEnvironmentDefault("LIBGL_DEBUG", "verbose");

        std::string details = "compiled_software_renderer=";
        details += UML_GPU_SOFTWARE_RENDERER ? "yes" : "no";
        details += " compiled_venus=";
        details += UML_GPU_HAS_VENUS ? "yes" : "no";
        details += " provider=";
        details += kProviderName;
        details += " driver_override_variable=";
        details += kDriverOverrideVariable;
        details += " driver_override=";
        details += environmentValue(kDriverOverrideVariable);
        details += " mesa_gl_version_override=";
        details += environmentValue("MESA_GL_VERSION_OVERRIDE");
        details += " allow_compressed_fallback=";
        details += environmentValue("allow_compressed_fallback");
        details += " gallium_driver=";
        details += environmentValue("GALLIUM_DRIVER");
        details += " libgl_always_software=";
        details += environmentValue("LIBGL_ALWAYS_SOFTWARE");
        details += " egl_log_level=";
        details += environmentValue("EGL_LOG_LEVEL");
        details += " mesa_debug=";
        details += environmentValue("MESA_DEBUG");
        details += " libgl_debug=";
        details += environmentValue("LIBGL_DEBUG");
        details += " dyld_framework_path=";
        details += environmentValue("DYLD_FRAMEWORK_PATH");
        details += " dyld_library_path=";
        details += environmentValue("DYLD_LIBRARY_PATH");
        writeGpuDiagnostic("gpu-runtime-environment", details);

        void* eglInitializeSymbol = ::dlsym(RTLD_DEFAULT, "eglInitialize");
        Dl_info symbolInfo {};
        if (eglInitializeSymbol != nullptr &&
            ::dladdr(eglInitializeSymbol, &symbolInfo) != 0 &&
            symbolInfo.dli_fname != nullptr) {
            writeGpuDiagnostic("egl-symbol-owner",
                std::string("eglInitialize=") + symbolInfo.dli_fname +
                " symbol=" + (symbolInfo.dli_sname == nullptr
                    ? "(unknown)" : symbolInfo.dli_sname));
        } else {
            writeGpuDiagnostic("egl-symbol-owner",
                "eglInitialize could not be resolved through RTLD_DEFAULT");
        }

#if !UML_GPU_SOFTWARE_RENDERER
        void* vkGetInstanceProcAddrSymbol =
            ::dlsym(RTLD_DEFAULT, "vkGetInstanceProcAddr");
        Dl_info vkSymbolInfo {};
        if (vkGetInstanceProcAddrSymbol != nullptr &&
            ::dladdr(vkGetInstanceProcAddrSymbol, &vkSymbolInfo) != 0 &&
            vkSymbolInfo.dli_fname != nullptr) {
            writeGpuDiagnostic("vulkan-symbol-owner",
                std::string("vkGetInstanceProcAddr=") + vkSymbolInfo.dli_fname +
                " symbol=" + (vkSymbolInfo.dli_sname == nullptr
                    ? "(unknown)" : vkSymbolInfo.dli_sname));
        } else {
            writeGpuDiagnostic("vulkan-symbol-owner",
                "vkGetInstanceProcAddr could not be resolved through RTLD_DEFAULT");
        }
#endif

        std::string images;
        const std::uint32_t imageCount = _dyld_image_count();
        for (std::uint32_t index = 0; index < imageCount; ++index) {
            const char* imageName = _dyld_get_image_name(index);
            if (imageName == nullptr)
                continue;
            const std::string_view name(imageName);
            if (name.find("EGL") == std::string_view::npos &&
                name.find("egl") == std::string_view::npos &&
                name.find("Mesa") == std::string_view::npos &&
                name.find("mesa") == std::string_view::npos &&
                name.find("zink") == std::string_view::npos &&
                name.find("swrast") == std::string_view::npos &&
                name.find("llvmpipe") == std::string_view::npos &&
                name.find("softpipe") == std::string_view::npos &&
                name.find("epoxy") == std::string_view::npos &&
                name.find("KosmicKrisp") == std::string_view::npos &&
                name.find("MoltenVK") == std::string_view::npos &&
                name.find("virgl") == std::string_view::npos)
                continue;
            if (!images.empty())
                images += " | ";
            images += imageName;
        }
        writeGpuDiagnostic("gpu-loaded-images",
            images.empty() ? "no matching GPU/EGL images in dyld image list"
                           : images);
    } catch (...) {
        writeGpuDiagnostic("gpu-runtime-environment",
            "diagnostic collection raised an exception");
    }
}

#if !UML_GPU_SOFTWARE_RENDERER
void reportVulkanDriverFailureProbe() noexcept
{
    try {
        using VkResult = std::int32_t;
        using VkStructureType = std::uint32_t;
        using VkFlags = std::uint32_t;
        using VkInstance = void*;
        using VkPhysicalDevice = void*;
        using PfnVoidFunction = void (*)();
        using PfnGetInstanceProcAddr = PfnVoidFunction (*)(VkInstance, const char*);

        constexpr VkResult kVkSuccess = 0;
        constexpr VkStructureType kVkStructureTypeApplicationInfo = 0;
        constexpr VkStructureType kVkStructureTypeInstanceCreateInfo = 1;
        constexpr std::uint32_t kVkApiVersion1_2 = (1U << 22U) | (2U << 12U);

        struct VkApplicationInfo {
            VkStructureType sType;
            const void* pNext;
            const char* pApplicationName;
            std::uint32_t applicationVersion;
            const char* pEngineName;
            std::uint32_t engineVersion;
            std::uint32_t apiVersion;
        };
        struct VkInstanceCreateInfo {
            VkStructureType sType;
            const void* pNext;
            VkFlags flags;
            const VkApplicationInfo* pApplicationInfo;
            std::uint32_t enabledLayerCount;
            const char* const* ppEnabledLayerNames;
            std::uint32_t enabledExtensionCount;
            const char* const* ppEnabledExtensionNames;
        };
        struct VkPhysicalDevicePropertiesPrefix {
            std::uint32_t apiVersion;
            std::uint32_t driverVersion;
            std::uint32_t vendorID;
            std::uint32_t deviceID;
            std::uint32_t deviceType;
            char deviceName[256];
            std::uint8_t tail[1024];
        };

        const auto getInstanceProcAddr =
            reinterpret_cast<PfnGetInstanceProcAddr>(
                ::dlsym(RTLD_DEFAULT, "vkGetInstanceProcAddr"));
        if (getInstanceProcAddr == nullptr) {
            writeGpuDiagnostic("vulkan-probe", "vkGetInstanceProcAddr unresolved");
            return;
        }
        using PfnCreateInstance = VkResult (*)(
            const VkInstanceCreateInfo*, const void*, VkInstance*);
        using PfnDestroyInstance = void (*)(VkInstance, const void*);
        using PfnEnumeratePhysicalDevices = VkResult (*)(
            VkInstance, std::uint32_t*, VkPhysicalDevice*);
        using PfnGetPhysicalDeviceProperties = void (*)(
            VkPhysicalDevice, void*);

        const auto createInstance = reinterpret_cast<PfnCreateInstance>(
            getInstanceProcAddr(nullptr, "vkCreateInstance"));
        if (createInstance == nullptr) {
            writeGpuDiagnostic("vulkan-probe", "vkCreateInstance unresolved");
            return;
        }
        const VkApplicationInfo appInfo {
            .sType = kVkStructureTypeApplicationInfo,
            .pNext = nullptr,
            .pApplicationName = "Kernarium",
            .applicationVersion = 1,
            .pEngineName = "Kernarium",
            .engineVersion = 1,
            .apiVersion = kVkApiVersion1_2,
        };
        const VkInstanceCreateInfo createInfo {
            .sType = kVkStructureTypeInstanceCreateInfo,
            .pNext = nullptr,
            .flags = 0,
            .pApplicationInfo = &appInfo,
            .enabledLayerCount = 0,
            .ppEnabledLayerNames = nullptr,
            .enabledExtensionCount = 0,
            .ppEnabledExtensionNames = nullptr,
        };
        VkInstance instance = nullptr;
        const VkResult createResult = createInstance(&createInfo, nullptr, &instance);
        if (createResult != kVkSuccess || instance == nullptr) {
            writeGpuDiagnostic(
                "vulkan-probe",
                "vkCreateInstance failed result=" + std::to_string(createResult));
            return;
        }
        const auto destroyInstance = reinterpret_cast<PfnDestroyInstance>(
            getInstanceProcAddr(instance, "vkDestroyInstance"));
        const auto enumeratePhysicalDevices =
            reinterpret_cast<PfnEnumeratePhysicalDevices>(
                getInstanceProcAddr(instance, "vkEnumeratePhysicalDevices"));
        const auto getPhysicalDeviceProperties =
            reinterpret_cast<PfnGetPhysicalDeviceProperties>(
                getInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties"));
        if (enumeratePhysicalDevices == nullptr) {
            writeGpuDiagnostic(
                "vulkan-probe", "vkEnumeratePhysicalDevices unresolved");
            if (destroyInstance != nullptr)
                destroyInstance(instance, nullptr);
            return;
        }
        std::uint32_t deviceCount = 0;
        const VkResult countResult =
            enumeratePhysicalDevices(instance, &deviceCount, nullptr);
        std::string summary = "vkCreateInstance=0 count_result=" +
            std::to_string(countResult) +
            " physical_device_count=" + std::to_string(deviceCount);
        if (countResult == kVkSuccess && deviceCount > 0) {
            std::vector<VkPhysicalDevice> devices(deviceCount);
            const VkResult listResult =
                enumeratePhysicalDevices(instance, &deviceCount, devices.data());
            summary += " list_result=" + std::to_string(listResult);
            if (listResult == kVkSuccess &&
                deviceCount > 0 &&
                getPhysicalDeviceProperties != nullptr) {
                VkPhysicalDevicePropertiesPrefix properties {};
                getPhysicalDeviceProperties(devices[0], &properties);
                properties.deviceName[sizeof(properties.deviceName) - 1] = '\0';
                const std::uint32_t apiMajor = (properties.apiVersion >> 22U) & 0x7fU;
                const std::uint32_t apiMinor = (properties.apiVersion >> 12U) & 0x3ffU;
                const std::uint32_t apiPatch = properties.apiVersion & 0xfffU;
                summary += " device0=" + std::string(properties.deviceName) +
                    " api=" + std::to_string(apiMajor) + "." +
                    std::to_string(apiMinor) + "." + std::to_string(apiPatch) +
                    " driver=" + std::to_string(properties.driverVersion);
            }
        }
        writeGpuDiagnostic("vulkan-probe", summary);
        if (destroyInstance != nullptr)
            destroyInstance(instance, nullptr);
    } catch (...) {
        writeGpuDiagnostic("vulkan-probe", "probe raised an exception");
    }
}
#endif

} // namespace

HostGlProvider::~HostGlProvider()
{
    std::lock_guard lock(mutex_);
    void* publishedDisplay = display_.load(std::memory_order_acquire);
    if (publishedDisplay == nullptr)
        return;
    const auto eglDisplay = static_cast<EGLDisplay>(publishedDisplay);
    // eglMakeCurrent releases the context of the calling thread's bound API.
    (void)bindClientApi();
    (void)eglMakeCurrent(
        eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    (void)eglTerminate(eglDisplay);
    display_.store(nullptr, std::memory_order_release);
    config_ = nullptr;
    sharedContext_ = nullptr;
}

void* HostGlProvider::display() noexcept
{
    try {
        std::lock_guard lock(mutex_);
        if (void* publishedDisplay =
                display_.load(std::memory_order_acquire)) {
            return publishedDisplay;
        }
        writeGpuDiagnostic("provider-display", "begin");
        // Mesa selects its Gallium driver from the process environment before
        // the first EGL call. Set the packaged driver's override and enable
        // Mesa diagnostics before eglBindAPI/eglQueryString can initialize
        // the loader. Preserve an explicit matching app setting.
        const char* driverOverride = std::getenv(kDriverOverrideVariable);
        if (driverOverride == nullptr ||
            std::string_view(driverOverride) != kDriverOverride) {
            (void)::setenv(kDriverOverrideVariable, kDriverOverride, 1);
        }
#if !UML_GPU_SOFTWARE_RENDERER && !UML_GPU_HAS_VENUS
        // MoltenVK on iOS 18 Metal 3 exposes Vulkan 1.4 without
        // VK_EXT_transform_feedback, and iOS Apple GPUs lack desktop BC/RGTC
        // compression (while natively supporting ETC2 and ASTC). Enable Mesa's
        // compressed-format fallback and expose OpenGL 3.3 Core so vrend can
        // initialize a hardware-accelerated desktop context with compute, SSBO,
        // image, ETC2, ASTC, and zero-copy Metal scanout extensions.
        setDiagnosticEnvironmentDefault("MESA_GL_VERSION_OVERRIDE", "3.3");
        setDiagnosticEnvironmentDefault("allow_compressed_fallback", "true");
#endif
        reportGpuRuntimeEnvironment();
        if (!bindClientApi()) {
            writeGpuDiagnostic("provider-display", "failed: eglBindAPI");
            return nullptr;
        }
        const EGLDeviceEXT device = softwareDevice();
        if (device == EGL_NO_DEVICE_EXT) {
            writeGpuDiagnostic("provider-display", "failed: no software EGL device");
            return nullptr;
        }
        const EGLAttrib displayAttributes[] {
            EGL_DEVICE_EXT, reinterpret_cast<EGLAttrib>(device),
            EGL_NONE,
        };
        const auto eglDisplay = eglGetPlatformDisplay(
            EGL_PLATFORM_SURFACELESS_MESA, nullptr, displayAttributes);
        if (eglDisplay == EGL_NO_DISPLAY) {
            reportEglFailure("display creation");
            return nullptr;
        }
        EGLint major = 0;
        EGLint minor = 0;
        if (eglInitialize(eglDisplay, &major, &minor) != EGL_TRUE) {
            const EGLint explicitError = eglGetError();
#if !UML_GPU_SOFTWARE_RENDERER
            reportVulkanDriverFailureProbe();
#endif
            writeGpuDiagnostic(
                "egl-explicit-device-display-info",
                eglDisplayStrings(eglDisplay));
            writeGpuDiagnostic(
                "egl-explicit-device-init",
                "failed error=0x" + [] (unsigned int value) {
                    constexpr char digits[] = "0123456789abcdef";
                    std::string encoded(4, '0');
                    for (int i = 3; i >= 0; --i) {
                        encoded[static_cast<std::size_t>(i)] = digits[value & 0xfU];
                        value >>= 4U;
                    }
                    return encoded;
                }(static_cast<unsigned int>(explicitError)));
            (void)eglTerminate(eglDisplay);

            // Compare the explicit-device path against Mesa's ordinary
            // surfaceless display. This is diagnostic only: even if the
            // default display initializes, do not publish or retain it here,
            // because it may be shared with another EGL client in-process.
            const EGLDisplay defaultDisplay = eglGetPlatformDisplay(
                EGL_PLATFORM_SURFACELESS_MESA, nullptr, nullptr);
            if (defaultDisplay == EGL_NO_DISPLAY) {
                const EGLint fallbackError = eglGetError();
                writeGpuDiagnostic(
                    "egl-default-surfaceless-probe",
                    "get-display failed error=0x" + [] (unsigned int value) {
                        constexpr char digits[] = "0123456789abcdef";
                        std::string encoded(4, '0');
                        for (int i = 3; i >= 0; --i) {
                            encoded[static_cast<std::size_t>(i)] = digits[value & 0xfU];
                            value >>= 4U;
                        }
                        return encoded;
                    }(static_cast<unsigned int>(fallbackError)));
            } else {
                EGLint fallbackMajor = 0;
                EGLint fallbackMinor = 0;
                if (eglInitialize(defaultDisplay, &fallbackMajor, &fallbackMinor) == EGL_TRUE) {
                    writeGpuDiagnostic(
                        "egl-default-surfaceless-probe",
                        "initialize success version=" +
                        std::to_string(fallbackMajor) + "." +
                        std::to_string(fallbackMinor));
                    (void)eglTerminate(defaultDisplay);
                } else {
                    const EGLint fallbackError = eglGetError();
                    writeGpuDiagnostic(
                        "egl-default-surfaceless-display-info",
                        eglDisplayStrings(defaultDisplay));
                    writeGpuDiagnostic(
                        "egl-default-surfaceless-probe",
                        "initialize failed error=0x" + [] (unsigned int value) {
                            constexpr char digits[] = "0123456789abcdef";
                            std::string encoded(4, '0');
                            for (int i = 3; i >= 0; --i) {
                                encoded[static_cast<std::size_t>(i)] = digits[value & 0xfU];
                                value >>= 4U;
                            }
                            return encoded;
                        }(static_cast<unsigned int>(fallbackError)));
                    (void)eglTerminate(defaultDisplay);
                }
            }
            return nullptr;
        }
        writeGpuDiagnostic("egl-initialize",
            "success version=" + std::to_string(major) + "." +
            std::to_string(minor));
        const EGLint configAttributes[] {
            EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
            EGL_RENDERABLE_TYPE, kRenderableType,
            EGL_RED_SIZE, 8,
            EGL_GREEN_SIZE, 8,
            EGL_BLUE_SIZE, 8,
            EGL_ALPHA_SIZE, 8,
            EGL_NONE,
        };
        EGLConfig eglConfig = nullptr;
        EGLint count = 0;
        if (eglChooseConfig(
                eglDisplay,
                configAttributes,
                &eglConfig,
                1,
                &count) != EGL_TRUE ||
            count != 1 || eglConfig == nullptr) {
            reportEglFailure("configuration selection");
            (void)eglTerminate(eglDisplay);
            return nullptr;
        }
        config_ = eglConfig;
        writeGpuDiagnostic("egl-config", "selected one pbuffer OpenGL config");
        std::fputs(kProviderMarker, stderr);
        display_.store(eglDisplay, std::memory_order_release);
        return eglDisplay;
    } catch (const std::exception& error) {
        writeGpuDiagnostic("provider-display-exception", error.what());
        return nullptr;
    } catch (...) {
        writeGpuDiagnostic("provider-display-exception", "unknown exception");
        return nullptr;
    }
}

HostGlProvider::ContextProbe HostGlProvider::probeContext(
    std::uint32_t major,
    std::uint32_t minor) noexcept
{
    ContextProbe result {
        .requestedMajor = major,
        .requestedMinor = minor,
    };
    if (display() == nullptr) {
        result.eglError = static_cast<std::uint32_t>(eglGetError());
        return result;
    }

    std::lock_guard lock(mutex_);
    const auto eglDisplay = static_cast<EGLDisplay>(
        display_.load(std::memory_order_acquire));
    const auto eglConfig = static_cast<EGLConfig>(config_);
    const EGLDisplay previousDisplay = eglGetCurrentDisplay();
    const EGLContext previousContext = eglGetCurrentContext();
    const EGLSurface previousDraw = eglGetCurrentSurface(EGL_DRAW);
    const EGLSurface previousRead = eglGetCurrentSurface(EGL_READ);
    EGLContext context = EGL_NO_CONTEXT;
    auto restore = [&] {
        if (previousDisplay != EGL_NO_DISPLAY) {
            (void)eglMakeCurrent(
                previousDisplay,
                previousDraw,
                previousRead,
                previousContext);
        } else {
            (void)eglMakeCurrent(
                eglDisplay,
                EGL_NO_SURFACE,
                EGL_NO_SURFACE,
                EGL_NO_CONTEXT);
        }
        if (context != EGL_NO_CONTEXT)
            (void)eglDestroyContext(eglDisplay, context);
    };

    try {
        const EGLint attributes[] {
            EGL_CONTEXT_MAJOR_VERSION_KHR, static_cast<EGLint>(major),
            EGL_CONTEXT_MINOR_VERSION_KHR, static_cast<EGLint>(minor),
            EGL_CONTEXT_OPENGL_PROFILE_MASK_KHR,
            EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT_KHR,
            EGL_NONE,
        };
        context = eglCreateContext(
            eglDisplay, eglConfig, EGL_NO_CONTEXT, attributes);
        if (context == EGL_NO_CONTEXT) {
            result.eglError = static_cast<std::uint32_t>(eglGetError());
            return result;
        }
        if (eglMakeCurrent(
                eglDisplay,
                EGL_NO_SURFACE,
                EGL_NO_SURFACE,
                context) != EGL_TRUE) {
            result.eglError = static_cast<std::uint32_t>(eglGetError());
            restore();
            return result;
        }

        GLint actualMajor = 0;
        GLint actualMinor = 0;
        GLint extensionCount = 0;
        glGetIntegerv(GL_MAJOR_VERSION, &actualMajor);
        glGetIntegerv(GL_MINOR_VERSION, &actualMinor);
        glGetIntegerv(GL_NUM_EXTENSIONS, &extensionCount);
        result.actualMajor = actualMajor < 0 ? 0U :
            static_cast<std::uint32_t>(actualMajor);
        result.actualMinor = actualMinor < 0 ? 0U :
            static_cast<std::uint32_t>(actualMinor);
        result.vendor = glString(GL_VENDOR);
        result.renderer = glString(GL_RENDERER);
        result.version = glString(GL_VERSION);
        result.shadingLanguageVersion =
            glString(GL_SHADING_LANGUAGE_VERSION);
        if (extensionCount > 0) {
            result.extensions.reserve(
                static_cast<std::size_t>(extensionCount));
            for (GLint index = 0; index < extensionCount; ++index) {
                const auto* extension = glGetStringi(
                    GL_EXTENSIONS, static_cast<GLuint>(index));
                if (extension != nullptr) {
                    result.extensions.emplace_back(
                        reinterpret_cast<const char*>(extension));
                }
            }
            std::ranges::sort(result.extensions);
            result.extensions.erase(
                std::unique(
                    result.extensions.begin(), result.extensions.end()),
                result.extensions.end());
        }
        result.created = true;
        result.eglError = EGL_SUCCESS;
        restore();
        return result;
    } catch (...) {
        result = ContextProbe {
            .requestedMajor = major,
            .requestedMinor = minor,
            .eglError = EGL_BAD_ALLOC,
        };
        restore();
        return result;
    }
}

std::uint64_t HostGlProvider::releaseCachedMemory() noexcept
{
    // No display, no driver screen: nothing is cached.
    if (display_.load(std::memory_order_acquire) == nullptr)
        return 0;
    void* entry = releaseCachedMemory_.load(std::memory_order_acquire);
    if (entry == nullptr) {
        entry = reinterpret_cast<void*>(
            eglGetProcAddress("eglReleaseCachedMemoryMESA"));
        if (entry == nullptr)
            return 0;
        releaseCachedMemory_.store(entry, std::memory_order_release);
    }
    const EGLint released =
        reinterpret_cast<EGLint (*)(void)>(entry)();
    return released > 0 ? static_cast<std::uint64_t>(released) : 0;
}

void* HostGlProvider::createContext(
    const virgl_renderer_gl_ctx_param& parameters) noexcept
{
    try {
        // vrend probes desktop versions from 4.6 downwards and never asks for
        // a compatibility profile on this provider.
        if (parameters.version != 2 || parameters.compat_ctx ||
            parameters.major_ver < 3 ||
            parameters.major_ver > 4) {
            writeGpuDiagnostic("egl-context-create",
                "rejected parameters version=" +
                std::to_string(parameters.version) + " major=" +
                std::to_string(parameters.major_ver) + " minor=" +
                std::to_string(parameters.minor_ver) + " compat=" +
                (parameters.compat_ctx ? "yes" : "no"));
            return nullptr;
        }
        // display() also binds the calling thread to the desktop API, which a
        // core profile mask needs: it is a bad attribute under OpenGL ES.
        if (display() == nullptr)
            return nullptr;
        std::lock_guard lock(mutex_);
        const auto eglDisplay = static_cast<EGLDisplay>(
            display_.load(std::memory_order_acquire));
        const auto eglConfig = static_cast<EGLConfig>(config_);
        EGLContext shared = EGL_NO_CONTEXT;
        if (parameters.shared) {
            shared = static_cast<EGLContext>(sharedContext_);
            if (shared == EGL_NO_CONTEXT)
                return nullptr;
        }
        const EGLint attributes[] {
            EGL_CONTEXT_MAJOR_VERSION_KHR,
            static_cast<EGLint>(parameters.major_ver),
            EGL_CONTEXT_MINOR_VERSION_KHR,
            static_cast<EGLint>(parameters.minor_ver),
            EGL_CONTEXT_OPENGL_PROFILE_MASK_KHR,
            EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT_KHR,
            EGL_NONE,
        };
        static std::atomic_uint32_t loggedContextCreates {0};
        const bool logThisCreate =
            loggedContextCreates.fetch_add(1, std::memory_order_relaxed) < 8;
        if (logThisCreate) {
            writeGpuDiagnostic("egl-context-create",
                "requested=" + std::to_string(parameters.major_ver) + "." +
                std::to_string(parameters.minor_ver) + " shared=" +
                (parameters.shared ? "yes" : "no"));
        }
        const auto context = eglCreateContext(
            eglDisplay, eglConfig, shared, attributes);
        if (context == EGL_NO_CONTEXT) {
            reportEglFailure("context creation");
            return nullptr;
        }
        if (!parameters.shared)
            sharedContext_ = context;
        if (logThisCreate)
            writeGpuDiagnostic("egl-context-create", "success");
        return context;
    } catch (...) {
        return nullptr;
    }
}

void HostGlProvider::destroyContext(void* context) noexcept
{
    try {
        if (context == nullptr)
            return;
        std::lock_guard lock(mutex_);
        if (sharedContext_ == context)
            sharedContext_ = nullptr;
        void* publishedDisplay = display_.load(std::memory_order_acquire);
        if (publishedDisplay != nullptr) {
            (void)eglDestroyContext(
                static_cast<EGLDisplay>(publishedDisplay),
                static_cast<EGLContext>(context));
        }
    } catch (...) {
    }
}

int HostGlProvider::makeCurrent(void* context) noexcept
{
    void* publishedDisplay = display_.load(std::memory_order_acquire);
    if (publishedDisplay == nullptr)
        return -EIO;
    if (!bindClientApi())
        return -EIO;
    if (eglMakeCurrent(
            static_cast<EGLDisplay>(publishedDisplay),
            EGL_NO_SURFACE,
            EGL_NO_SURFACE,
            static_cast<EGLContext>(context)) == EGL_TRUE) {
        static std::atomic_bool loggedMakeCurrent {false};
        if (!loggedMakeCurrent.exchange(true, std::memory_order_relaxed))
            writeGpuDiagnostic("egl-make-current", "success");
        if (context != nullptr) {
            static std::atomic_bool loggedGlContextInfo {false};
            if (!loggedGlContextInfo.exchange(true, std::memory_order_relaxed)) {
                writeGpuDiagnostic(
                    "gl-context-info",
                    "vendor=" + glString(GL_VENDOR) +
                        " | renderer=" + glString(GL_RENDERER) +
                        " | version=" + glString(GL_VERSION) +
                        " | glsl=" + glString(GL_SHADING_LANGUAGE_VERSION));
            }
        }
        return 0;
    }
    reportEglFailure("make-current");
    return -EIO;
}

} // namespace uml::gpu
