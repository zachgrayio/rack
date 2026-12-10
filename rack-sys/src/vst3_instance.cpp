#include "rack_vst3.h"
#include "public.sdk/source/vst/hosting/module.h"
#include "public.sdk/source/vst/hosting/plugprovider.h"
#include "public.sdk/source/vst/hosting/hostclasses.h"
#include "public.sdk/source/vst/hosting/processdata.h"
#include "public.sdk/source/vst/hosting/parameterchanges.h"
#include "public.sdk/source/vst/hosting/eventlist.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "pluginterfaces/vst/ivstunits.h"
#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/vst/ivsthostapplication.h"
#include "pluginterfaces/gui/iplugview.h"

#include <vector>
#include <string>
#include <unordered_map>
#include <cstring>
#include <mutex>
#include <memory>
#include <atomic>
#include <thread>
#include <condition_variable>
#include <algorithm>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#include <ole2.h>
#endif

using namespace VST3;
using namespace Steinberg;
using namespace Steinberg::Vst;

// Global mutex for VST3 lifecycle operations
// VST3 module loading/unloading is not guaranteed to be thread-safe
static std::mutex g_vst3_lifecycle_mutex;

// Helper: Convert UTF-16 to UTF-8
// VST3 uses char16 (UTF-16) for strings
// Handles surrogate pairs and malformed input safely
static std::string utf16_to_utf8(const char16* utf16_str) {
    if (!utf16_str) {
        return "";
    }

    std::string result;
    result.reserve(128);

    // Safety limit to prevent infinite loops on corrupted data
    // VST3 spec limits plugin names to 256 chars
    const size_t MAX_STRING_LENGTH = 4096;
    size_t processed = 0;

    while (*utf16_str && processed < MAX_STRING_LENGTH) {
        char16 c = *utf16_str++;
        processed++;

        // UTF-16 to UTF-8 conversion with complete error handling
        if (c < 0x80) {
            // U+0000 to U+007F: ASCII range (1 byte in UTF-8)
            result.push_back(static_cast<char>(c));
        }
        else if (c < 0x800) {
            // U+0080 to U+07FF: 2 bytes in UTF-8
            result.push_back(static_cast<char>(0xC0 | (c >> 6)));
            result.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
        else if (c >= 0xD800 && c <= 0xDBFF) {
            // High surrogate (U+D800 to U+DBFF): Start of surrogate pair
            // Must be followed by low surrogate to form valid codepoint

            // Safety check: Ensure we haven't reached end of string
            if (*utf16_str == 0) {
                // Malformed: High surrogate at end of string
                result.append("\xEF\xBF\xBD"); // UTF-8 replacement character U+FFFD
                break;
            }

            char16 low = *utf16_str;

            // Validate low surrogate range (U+DC00 to U+DFFF)
            if (low >= 0xDC00 && low <= 0xDFFF) {
                // Valid surrogate pair - decode to codepoint U+10000 to U+10FFFF
                utf16_str++;
                processed++;

                uint32_t high_bits = (c & 0x3FF);      // 10 bits from high surrogate
                uint32_t low_bits = (low & 0x3FF);     // 10 bits from low surrogate
                uint32_t codepoint = 0x10000 + (high_bits << 10) + low_bits;

                // Validate codepoint is within valid Unicode range
                // Max valid codepoint is 0x10FFFF (which is exactly 0x10000 + (0x3FF << 10) + 0x3FF)
                if (codepoint > 0x10FFFF) {
                    // Overflow - invalid codepoint (should never happen with valid surrogates)
                    result.append("\xEF\xBF\xBD"); // UTF-8 replacement character U+FFFD
                } else {
                    // Encode as 4-byte UTF-8 sequence
                    result.push_back(static_cast<char>(0xF0 | (codepoint >> 18)));
                    result.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F)));
                    result.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
                    result.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
                }
            } else {
                // Malformed: High surrogate not followed by low surrogate
                result.append("\xEF\xBF\xBD"); // UTF-8 replacement character U+FFFD
            }
        }
        else if (c >= 0xDC00 && c <= 0xDFFF) {
            // Malformed: Low surrogate (U+DC00 to U+DFFF) without preceding high surrogate
            result.append("\xEF\xBF\xBD"); // UTF-8 replacement character U+FFFD
        }
        else {
            // U+0800 to U+FFFF (excluding surrogates): 3 bytes in UTF-8
            result.push_back(static_cast<char>(0xE0 | (c >> 12)));
            result.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            result.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }

    return result;
}

// Helper: Convert hex string to UID
static bool string_to_uid(const char* str, VST3::UID& uid) {
    if (!str) {
        return false;
    }
    auto uid_opt = VST3::UID::fromString(std::string(str));
    if (!uid_opt) {
        return false;
    }
    uid = *uid_opt;
    return true;
}

// Memory stream implementation for state serialization
class MemoryStream : public IBStream {
public:
    MemoryStream() : position_(0) {
        FUNKNOWN_CTOR
    }
    MemoryStream(const uint8_t* data, size_t size) : position_(0) {
        FUNKNOWN_CTOR
        buffer_.assign(data, data + size);
    }

    virtual ~MemoryStream() {
        FUNKNOWN_DTOR
    }

    // IUnknown
    DECLARE_FUNKNOWN_METHODS

    // IBStream
    tresult PLUGIN_API read(void* buffer, int32 numBytes, int32* numBytesRead) override {
        if (!buffer || numBytes < 0) {
            return kInvalidArgument;
        }

        int32 available = static_cast<int32>(buffer_.size()) - position_;
        int32 to_read = std::min(numBytes, available);

        if (to_read > 0) {
            memcpy(buffer, buffer_.data() + position_, to_read);
            position_ += to_read;
        }

        if (numBytesRead) {
            *numBytesRead = to_read;
        }

        return to_read == numBytes ? kResultOk : kResultFalse;
    }

    tresult PLUGIN_API write(void* buffer, int32 numBytes, int32* numBytesWritten) override {
        if (!buffer || numBytes < 0) {
            return kInvalidArgument;
        }

        // Resize buffer if needed
        if (position_ + numBytes > static_cast<int32>(buffer_.size())) {
            buffer_.resize(position_ + numBytes);
        }

        memcpy(buffer_.data() + position_, buffer, numBytes);
        position_ += numBytes;

        if (numBytesWritten) {
            *numBytesWritten = numBytes;
        }

        return kResultOk;
    }

    tresult PLUGIN_API seek(int64 pos, int32 mode, int64* result) override {
        // Calculate new position as int64 to prevent overflow/truncation
        int64 new_position = position_;

        switch (mode) {
            case kIBSeekSet:
                new_position = pos;
                break;
            case kIBSeekCur:
                new_position = static_cast<int64>(position_) + pos;
                break;
            case kIBSeekEnd:
                new_position = static_cast<int64>(buffer_.size()) + pos;
                break;
            default:
                return kInvalidArgument;
        }

        // Clamp to valid range [0, buffer_size]
        if (new_position < 0) {
            new_position = 0;
        }
        int64 buffer_size = static_cast<int64>(buffer_.size());
        if (new_position > buffer_size) {
            new_position = buffer_size;
        }

        // Safe to cast after clamping
        position_ = static_cast<int32>(new_position);

        if (result) {
            *result = position_;
        }

        return kResultOk;
    }

    tresult PLUGIN_API tell(int64* pos) override {
        if (!pos) {
            return kInvalidArgument;
        }
        *pos = position_;
        return kResultOk;
    }

    // Accessors
    const std::vector<uint8_t>& getData() const { return buffer_; }
    size_t getSize() const { return buffer_.size(); }
    void clear() { buffer_.clear(); position_ = 0; }

private:
    std::vector<uint8_t> buffer_;
    int32 position_;
};

IMPLEMENT_REFCOUNT(MemoryStream)

tresult PLUGIN_API MemoryStream::queryInterface(const TUID _iid, void** obj) {
    QUERY_INTERFACE(_iid, obj, FUnknown::iid, IBStream)
    QUERY_INTERFACE(_iid, obj, IBStream::iid, IBStream)
    *obj = nullptr;
    return kNoInterface;
}

// Shared bridge between a live RackVST3Plugin (on the audio thread) and its
// optional native editor window / UI handle (on the main Win32 UI thread).
struct EditorBridge {
    std::mutex state_mutex;
    bool alive = true;
    IPtr<IComponent> component;
    IPtr<IEditController> controller;
    std::string title;

    // Parameter edits made inside the plugin's native GUI, drained non-blocking
    // at the start of rack_vst3_plugin_process().
    std::mutex param_mutex;
    std::vector<std::pair<ParamID, ParamValue>> gui_param_edits;

    // Map from VST3 ParamID -> 0-based parameter index, plus pending UI slider updates
    // drained by host UIs (egui/ratatui) for two-way live sync.
    std::mutex ui_sync_mutex;
    std::unordered_map<ParamID, uint32_t> param_id_to_index;
    std::vector<std::pair<uint32_t, float>> ui_param_updates;

    std::atomic<bool> editor_open{false};
#ifdef _WIN32
    HWND hwnd = nullptr;
    DWORD ui_thread_id = 0;
#endif
};

// IComponentHandler forwards parameter edits from the plugin's native GUI
// into EditorBridge::gui_param_edits (audio thread) AND ui_param_updates (host UI).
class RackComponentHandler : public IComponentHandler {
public:
    explicit RackComponentHandler(std::shared_ptr<EditorBridge> bridge)
        : bridge_(std::move(bridge)) {
        FUNKNOWN_CTOR
    }

    virtual ~RackComponentHandler() {
        FUNKNOWN_DTOR
    }

    DECLARE_FUNKNOWN_METHODS

    tresult PLUGIN_API beginEdit(ParamID /*id*/) override { return kResultOk; }

    tresult PLUGIN_API performEdit(ParamID id, ParamValue valueNormalized) override {
        if (bridge_) {
            {
                std::lock_guard<std::mutex> lock(bridge_->param_mutex);
                bridge_->gui_param_edits.emplace_back(id, valueNormalized);
            }
            {
                std::lock_guard<std::mutex> lock(bridge_->ui_sync_mutex);
                auto it = bridge_->param_id_to_index.find(id);
                if (it != bridge_->param_id_to_index.end()) {
                    float clamped = static_cast<float>(valueNormalized);
                    if (clamped < 0.0f) clamped = 0.0f;
                    if (clamped > 1.0f) clamped = 1.0f;
                    // Update existing pending entry for the same param if present, else append.
                    bool updated = false;
                    for (auto& entry : bridge_->ui_param_updates) {
                        if (entry.first == it->second) {
                            entry.second = clamped;
                            updated = true;
                            break;
                        }
                    }
                    if (!updated && bridge_->ui_param_updates.size() < 512) {
                        bridge_->ui_param_updates.emplace_back(it->second, clamped);
                    }
                }
            }
        }
        return kResultOk;
    }

    tresult PLUGIN_API endEdit(ParamID /*id*/) override { return kResultOk; }

    tresult PLUGIN_API restartComponent(int32 /*flags*/) override { return kResultOk; }

private:
    std::shared_ptr<EditorBridge> bridge_;
};

IMPLEMENT_REFCOUNT(RackComponentHandler)

tresult PLUGIN_API RackComponentHandler::queryInterface(const TUID _iid, void** obj) {
    QUERY_INTERFACE(_iid, obj, FUnknown::iid, IComponentHandler)
    QUERY_INTERFACE(_iid, obj, IComponentHandler::iid, IComponentHandler)
    *obj = nullptr;
    return kNoInterface;
}

static void close_editor_bridge(EditorBridge& bridge) {
#ifdef _WIN32
    HWND hwnd_to_close = nullptr;
    DWORD owner_tid = 0;
    {
        std::lock_guard<std::mutex> lock(bridge.state_mutex);
        hwnd_to_close = bridge.hwnd;
        owner_tid = bridge.ui_thread_id;
    }
    if (hwnd_to_close && IsWindow(hwnd_to_close)) {
        if (GetCurrentThreadId() == owner_tid) {
            // Same UI thread that created the HWND: send WM_CLOSE synchronously so
            // view->removed() + DestroyWindow() finish immediately before returning.
            SendMessageW(hwnd_to_close, WM_CLOSE, 0, 0);
        } else {
            // Different thread (e.g. off-thread plugin drop): post WM_CLOSE asynchronously.
            PostMessageW(hwnd_to_close, WM_CLOSE, 0, 0);
        }
    }
#else
    (void)bridge;
#endif
}

// Internal plugin state
struct RackVST3Plugin {
    // Module and factory
    Hosting::Module::Ptr module;

    // Component and controller
    IPtr<IComponent> component;
    IPtr<IAudioProcessor> processor;
    IPtr<IEditController> controller;

    // Connection proxy (if component != controller)
    IPtr<IConnectionPoint> component_cp;
    IPtr<IConnectionPoint> controller_cp;

    // Native GUI bridge + component handler
    std::shared_ptr<EditorBridge> editor_bridge;
    IPtr<RackComponentHandler> component_handler;

    // Plugin info
    std::string path;
    VST3::UID uid;

    // Audio configuration
    double sample_rate = 0.0;
    uint32_t max_block_size = 0;
    bool initialized = false;

    // I/O configuration
    int32 num_input_channels = 0;
    int32 num_output_channels = 0;

    // Processing structures
    HostProcessData process_data;
    ProcessContext process_context = {};
    ParameterChanges input_param_changes;
    ParameterChanges output_param_changes;
    EventList input_events;
    EventList output_events;

    // Audio buffers (for pointer arrays)
    std::vector<float*> input_ptrs;
    std::vector<float*> output_ptrs;

    // Parameter cache
    struct ParameterInfo {
        ParamID id;
        std::string title;
        std::string units;
        ParamValue min_value;
        ParamValue max_value;
        ParamValue default_value;
    };
    std::vector<ParameterInfo> parameters;

    // Preset cache (factory presets from IUnitInfo)
    struct PresetInfo {
        int32 program_list_id;
        int32 program_index;
        std::string name;
    };
    std::vector<PresetInfo> presets;
};

// ============================================================================
// Plugin Instance Implementation
// ============================================================================

RackVST3Plugin* rack_vst3_plugin_new(const char* path, const char* uid) {
    if (!path || !uid) {
        return nullptr;
    }

    std::lock_guard<std::mutex> lock(g_vst3_lifecycle_mutex);

    auto plugin = new(std::nothrow) RackVST3Plugin();
    if (!plugin) {
        return nullptr;
    }

    plugin->path = path;

    // Parse UID
    if (!string_to_uid(uid, plugin->uid)) {
        delete plugin;
        return nullptr;
    }

    // Load module
    std::string error_description;
    plugin->module = Hosting::Module::create(path, error_description);
    if (!plugin->module) {
        delete plugin;
        return nullptr;
    }

    // Create component
    const auto& factory = plugin->module->getFactory();
    plugin->component = factory.createInstance<IComponent>(plugin->uid);
    if (!plugin->component) {
        delete plugin;
        return nullptr;
    }

    // Get processor interface
    plugin->processor = U::cast<IAudioProcessor>(plugin->component);
    if (!plugin->processor) {
        delete plugin;
        return nullptr;
    }

    // Initialize component
    if (plugin->component->initialize(FUnknownPtr<IHostApplication>(new HostApplication())) != kResultOk) {
        // Component creation succeeded but initialization failed - no need to terminate
        // IPtr will automatically release when plugin is deleted
        plugin->component = nullptr;
        plugin->processor = nullptr;
        plugin->module = nullptr;
        delete plugin;
        return nullptr;
    }

    // Try to get edit controller
    TUID controllerCID;
    if (plugin->component->getControllerClassId(controllerCID) == kResultTrue) {
        // Controller is separate from component
        VST3::UID controllerUID = VST3::UID::fromTUID(controllerCID);

        plugin->controller = factory.createInstance<IEditController>(controllerUID);
        if (plugin->controller) {
            // Initialize controller - if this fails, clean up properly
            if (plugin->controller->initialize(FUnknownPtr<IHostApplication>(new HostApplication())) != kResultOk) {
                // Controller init failed - terminate component and clean up
                plugin->component->terminate();
                plugin->controller = nullptr;
                plugin->component = nullptr;
                plugin->processor = nullptr;
                plugin->module = nullptr;
                delete plugin;
                return nullptr;
            }
        }
    } else {
        // Component is also the controller (single component architecture)
        plugin->controller = U::cast<IEditController>(plugin->component);
    }

    // Set up connection points if controller is separate
    if (plugin->controller && reinterpret_cast<void*>(plugin->controller.get()) != reinterpret_cast<void*>(plugin->component.get())) {
        plugin->component_cp = U::cast<IConnectionPoint>(plugin->component);
        plugin->controller_cp = U::cast<IConnectionPoint>(plugin->controller);

        if (plugin->component_cp && plugin->controller_cp) {
            plugin->component_cp->connect(plugin->controller_cp);
            plugin->controller_cp->connect(plugin->component_cp);
        }
    }

    // Set up shared editor bridge + component handler so native GUI edits reach audio thread
    plugin->editor_bridge = std::make_shared<EditorBridge>();
    plugin->editor_bridge->component = plugin->component;
    plugin->editor_bridge->controller = plugin->controller;
    if (plugin->controller) {
        plugin->component_handler = IPtr<RackComponentHandler>(
            new RackComponentHandler(plugin->editor_bridge), false);
        plugin->controller->setComponentHandler(plugin->component_handler);

        // Synchronize initial component state into controller (important for split VST3s)
        IPtr<MemoryStream> init_stream(new MemoryStream(), false);
        if (plugin->component->getState(init_stream) == kResultOk && init_stream->getSize() > 0) {
            init_stream->seek(0, IBStream::kIBSeekSet, nullptr);
            plugin->controller->setComponentState(init_stream);
        }
    }

    return plugin;
}

void rack_vst3_plugin_free(RackVST3Plugin* plugin) {
    if (!plugin) {
        return;
    }

    // Close any open native editor window BEFORE acquiring lifecycle mutex / unloading DLL
    if (plugin->editor_bridge) {
        close_editor_bridge(*plugin->editor_bridge);
        std::lock_guard<std::mutex> lock(plugin->editor_bridge->state_mutex);
        plugin->editor_bridge->alive = false;
        plugin->editor_bridge->component = nullptr;
        plugin->editor_bridge->controller = nullptr;
    }

    std::lock_guard<std::mutex> lock(g_vst3_lifecycle_mutex);

    if (plugin->controller && plugin->component_handler) {
        plugin->controller->setComponentHandler(nullptr);
    }
    plugin->component_handler = nullptr;

    // Stop processing and deactivate if active
    if (plugin->initialized) {
        if (plugin->processor) {
            plugin->processor->setProcessing(false);
        }
        if (plugin->component) {
            plugin->component->setActive(false);
        }
    }

    // Disconnect and release connection points BEFORE unloading module
    if (plugin->component_cp && plugin->controller_cp) {
        plugin->component_cp->disconnect(plugin->controller_cp);
        plugin->controller_cp->disconnect(plugin->component_cp);
    }
    plugin->component_cp = nullptr;
    plugin->controller_cp = nullptr;

    // Terminate and release controller (even in single-component plugins, release IPtr before module unload)
    bool separate_controller = plugin->controller
        && reinterpret_cast<void*>(plugin->controller.get()) != reinterpret_cast<void*>(plugin->component.get());
    if (separate_controller) {
        plugin->controller->terminate();
    }
    plugin->controller = nullptr;

    // Release processor IPtr before terminating component
    plugin->processor = nullptr;

    // Terminate and release component
    if (plugin->component) {
        plugin->component->terminate();
        plugin->component = nullptr;
    }

    // Only unload the DLL after EVERY COM interface pointer into it has been released
    plugin->module = nullptr;

    delete plugin;
}

int rack_vst3_plugin_initialize(RackVST3Plugin* plugin, double sample_rate, uint32_t max_block_size) {
    if (!plugin || !plugin->component || !plugin->processor) {
        return RACK_VST3_ERROR_INVALID_PARAM;
    }

    std::lock_guard<std::mutex> lock(g_vst3_lifecycle_mutex);

    plugin->sample_rate = sample_rate;
    plugin->max_block_size = max_block_size;

    // Setup processing with 32-bit float samples in realtime mode
    ProcessSetup setup;
    setup.processMode = kRealtime;
    setup.symbolicSampleSize = kSample32;
    setup.maxSamplesPerBlock = max_block_size;
    setup.sampleRate = sample_rate;

    if (plugin->processor->setupProcessing(setup) != kResultOk) {
        return RACK_VST3_ERROR_GENERIC;
    }

    // Get bus configuration
    int32 numInputBuses = plugin->component->getBusCount(kAudio, kInput);
    int32 numOutputBuses = plugin->component->getBusCount(kAudio, kOutput);

    // Activate main audio buses
    if (numInputBuses > 0) {
        plugin->component->activateBus(kAudio, kInput, 0, true);
        BusInfo busInfo;
        if (plugin->component->getBusInfo(kAudio, kInput, 0, busInfo) == kResultOk) {
            plugin->num_input_channels = busInfo.channelCount;
        }
    }

    if (numOutputBuses > 0) {
        plugin->component->activateBus(kAudio, kOutput, 0, true);
        BusInfo busInfo;
        if (plugin->component->getBusInfo(kAudio, kOutput, 0, busInfo) == kResultOk) {
            plugin->num_output_channels = busInfo.channelCount;
        }
    }

    // Activate component
    if (plugin->component->setActive(true) != kResultOk) {
        return RACK_VST3_ERROR_GENERIC;
    }

    // Start processing
    if (plugin->processor->setProcessing(true) != kResultOk) {
        plugin->component->setActive(false);
        return RACK_VST3_ERROR_GENERIC;
    }

    // Prepare process_data once during initialization with bufferSamples=0 so
    // HostProcessData owns the pointer arrays (channelBufferOwner=false) while
    // caller-supplied planar audio buffers are bound zero-copy per process() call.
    plugin->process_data.prepare(*plugin->component, 0, kSample32);

    // Initialize default host transport context (120 BPM, 4/4) so tempo-synced plugins
    // immediately have valid timing even before the first set_transport() call.
    std::memset(&plugin->process_context, 0, sizeof(plugin->process_context));
    plugin->process_context.sampleRate = sample_rate;
    plugin->process_context.tempo = 120.0;
    plugin->process_context.timeSigNumerator = 4;
    plugin->process_context.timeSigDenominator = 4;
    plugin->process_context.state =
        ProcessContext::kTempoValid |
        ProcessContext::kTimeSigValid |
        ProcessContext::kProjectTimeMusicValid |
        ProcessContext::kBarPositionValid;

    // Build parameter cache
    if (plugin->controller) {
        int32 param_count = plugin->controller->getParameterCount();
        plugin->parameters.clear();
        plugin->parameters.reserve(param_count);

        for (int32 i = 0; i < param_count; ++i) {
            ParameterInfo vst3_param_info;
            if (plugin->controller->getParameterInfo(i, vst3_param_info) == kResultOk) {
                RackVST3Plugin::ParameterInfo info;
                info.id = vst3_param_info.id;

                // Convert UTF-16 to UTF-8 (proper conversion for international characters)
                info.title = utf16_to_utf8(vst3_param_info.title);
                info.units = utf16_to_utf8(vst3_param_info.units);

                // VST3 parameters are already normalized 0.0-1.0
                info.min_value = 0.0;
                info.max_value = 1.0;
                info.default_value = vst3_param_info.defaultNormalizedValue;

                plugin->parameters.push_back(info);
            }
        }
        if (plugin->editor_bridge) {
            std::lock_guard<std::mutex> lock(plugin->editor_bridge->ui_sync_mutex);
            plugin->editor_bridge->param_id_to_index.clear();
            for (size_t idx = 0; idx < plugin->parameters.size(); ++idx) {
                plugin->editor_bridge->param_id_to_index[plugin->parameters[idx].id] =
                    static_cast<uint32_t>(idx);
            }
        }
    }

    // Enumerate factory presets if available
    IPtr<IUnitInfo> unit_info = U::cast<IUnitInfo>(plugin->controller);
    if (unit_info) {
        int32 program_list_count = unit_info->getProgramListCount();
        for (int32 i = 0; i < program_list_count; ++i) {
            ProgramListInfo list_info;
            if (unit_info->getProgramListInfo(i, list_info) == kResultOk) {
                // Enumerate programs in this list
                for (int32 j = 0; j < list_info.programCount; ++j) {
                    String128 program_name;
                    if (unit_info->getProgramName(list_info.id, j, program_name) == kResultOk) {
                        RackVST3Plugin::PresetInfo preset;
                        preset.program_list_id = list_info.id;
                        preset.program_index = j;
                        preset.name = utf16_to_utf8(program_name);
                        plugin->presets.push_back(preset);
                    }
                }
            }
        }
    }

    plugin->initialized = true;
    return RACK_VST3_OK;
}

int rack_vst3_plugin_is_initialized(RackVST3Plugin* plugin) {
    return (plugin && plugin->initialized) ? 1 : 0;
}

int rack_vst3_plugin_reset(RackVST3Plugin* plugin) {
    // Check null pointer BEFORE acquiring mutex (no lock needed if null)
    if (!plugin) {
        return RACK_VST3_ERROR_NOT_INITIALIZED;
    }

    // Acquire mutex BEFORE checking state to prevent TOCTOU race condition
    // Without this, another thread could change initialized between check and lock
    std::lock_guard<std::mutex> lock(g_vst3_lifecycle_mutex);

    if (!plugin->initialized || !plugin->component) {
        return RACK_VST3_ERROR_NOT_INITIALIZED;
    }

    // VST3 doesn't have a direct "reset" like AudioUnit
    // We can deactivate and reactivate the component
    plugin->component->setActive(false);
    if (plugin->component->setActive(true) != kResultOk) {
        return RACK_VST3_ERROR_GENERIC;
    }

    return RACK_VST3_OK;
}

int rack_vst3_plugin_get_input_channels(RackVST3Plugin* plugin) {
    if (!plugin || !plugin->initialized) {
        return 0;
    }
    return plugin->num_input_channels;
}

int rack_vst3_plugin_get_output_channels(RackVST3Plugin* plugin) {
    if (!plugin || !plugin->initialized) {
        return 0;
    }
    return plugin->num_output_channels;
}

int rack_vst3_plugin_set_transport(
    RackVST3Plugin* plugin,
    double tempo_bpm,
    int32_t time_sig_num,
    int32_t time_sig_den,
    int is_playing,
    int64_t project_time_samples,
    double project_time_music,
    double bar_position_music)
{
    if (!plugin || !plugin->initialized) {
        return RACK_VST3_ERROR_NOT_INITIALIZED;
    }
    if (tempo_bpm <= 0.0 || time_sig_num <= 0 || time_sig_den <= 0) {
        return RACK_VST3_ERROR_INVALID_PARAM;
    }
    auto& ctx = plugin->process_context;
    ctx.sampleRate = plugin->sample_rate;
    ctx.tempo = tempo_bpm;
    ctx.timeSigNumerator = time_sig_num;
    ctx.timeSigDenominator = time_sig_den;
    ctx.projectTimeSamples = project_time_samples;
    ctx.projectTimeMusic = project_time_music;
    ctx.barPositionMusic = bar_position_music;
    ctx.state =
        ProcessContext::kTempoValid |
        ProcessContext::kTimeSigValid |
        ProcessContext::kProjectTimeMusicValid |
        ProcessContext::kBarPositionValid |
        (is_playing ? ProcessContext::kPlaying : 0);
    return RACK_VST3_OK;
}

int rack_vst3_plugin_process(
    RackVST3Plugin* plugin,
    const float* const* inputs,
    uint32_t num_input_channels,
    float* const* outputs,
    uint32_t num_output_channels,
    uint32_t frames)
{
    if (!plugin || !plugin->initialized || !plugin->processor) {
        return RACK_VST3_ERROR_NOT_INITIALIZED;
    }

    // Validate input parameters to prevent buffer overruns
    // Channel counts must match what was configured during initialization
    if (num_input_channels != static_cast<uint32_t>(plugin->num_input_channels)) {
        return RACK_VST3_ERROR_INVALID_PARAM;
    }
    if (num_output_channels != static_cast<uint32_t>(plugin->num_output_channels)) {
        return RACK_VST3_ERROR_INVALID_PARAM;
    }
    // Frame count must not exceed the max block size configured during initialization
    if (frames > plugin->max_block_size) {
        return RACK_VST3_ERROR_INVALID_PARAM;
    }

    // Validate buffer pointers when channel counts > 0
    if (num_input_channels > 0 && !inputs) {
        return RACK_VST3_ERROR_INVALID_PARAM;
    }
    if (num_output_channels > 0 && !outputs) {
        return RACK_VST3_ERROR_INVALID_PARAM;
    }

    // Update dynamic fields only (prepare() was called during initialization)
    plugin->process_data.numSamples = frames;

    // Bind caller-supplied planar buffers into bus 0 without overwriting the
    // HostProcessData-owned channelBuffers32 pointer array.
    if (num_input_channels > 0) {
        plugin->process_data.setChannelBuffers(
            kInput,
            0,
            const_cast<float**>(inputs),
            static_cast<int32>(num_input_channels));
        plugin->process_data.inputs[0].silenceFlags = 0;
    }

    if (num_output_channels > 0) {
        plugin->process_data.setChannelBuffers(
            kOutput,
            0,
            const_cast<float**>(outputs),
            static_cast<int32>(num_output_channels));
        plugin->process_data.outputs[0].silenceFlags = 0;
    }

    // Drain any parameter edits performed inside the plugin's native GUI (non-blocking)
    if (plugin->editor_bridge) {
        std::unique_lock<std::mutex> lock(plugin->editor_bridge->param_mutex, std::try_to_lock);
        if (lock.owns_lock() && !plugin->editor_bridge->gui_param_edits.empty()) {
            for (const auto& edit : plugin->editor_bridge->gui_param_edits) {
                int32 qidx = 0;
                IParamValueQueue* queue = plugin->input_param_changes.addParameterData(edit.first, qidx);
                if (queue) {
                    int32 pidx = 0;
                    queue->addPoint(0, edit.second, pidx);
                }
            }
            plugin->editor_bridge->gui_param_edits.clear();
        }
    }

    // Set parameter, event, and host transport context interfaces
    plugin->process_data.processContext = &plugin->process_context;
    plugin->process_data.inputParameterChanges = &plugin->input_param_changes;
    plugin->process_data.outputParameterChanges = &plugin->output_param_changes;
    plugin->process_data.inputEvents = &plugin->input_events;
    plugin->process_data.outputEvents = &plugin->output_events;

    // Process
    tresult result = plugin->processor->process(plugin->process_data);

    // Advance transport counters so plugins see monotonic time even if caller omits set_transport
    plugin->process_context.projectTimeSamples += static_cast<int64>(frames);
    if (plugin->sample_rate > 0.0 && plugin->process_context.tempo > 0.0) {
        double delta_quarters = (static_cast<double>(frames) / plugin->sample_rate)
            * (plugin->process_context.tempo / 60.0);
        plugin->process_context.projectTimeMusic += delta_quarters;
    }

    // Clear input/output events and parameter changes for next call
    plugin->input_events.clear();
    plugin->input_param_changes.clearQueue();
    plugin->output_events.clear();
    plugin->output_param_changes.clearQueue();

    return (result == kResultOk) ? RACK_VST3_OK : RACK_VST3_ERROR_GENERIC;
}

// ============================================================================
// Parameter API
// ============================================================================

int rack_vst3_plugin_parameter_count(RackVST3Plugin* plugin) {
    if (!plugin || !plugin->controller) {
        return 0;
    }
    return static_cast<int>(plugin->parameters.size());
}

int rack_vst3_plugin_get_parameter(RackVST3Plugin* plugin, uint32_t index, float* value) {
    if (!plugin || !plugin->controller || !value) {
        return RACK_VST3_ERROR_INVALID_PARAM;
    }

    if (index >= plugin->parameters.size()) {
        return RACK_VST3_ERROR_INVALID_PARAM;
    }

    ParamID param_id = plugin->parameters[index].id;
    ParamValue normalized = plugin->controller->getParamNormalized(param_id);
    *value = static_cast<float>(normalized);

    return RACK_VST3_OK;
}

int rack_vst3_plugin_set_parameter(RackVST3Plugin* plugin, uint32_t index, float value) {
    if (!plugin || !plugin->controller) {
        return RACK_VST3_ERROR_INVALID_PARAM;
    }

    if (index >= plugin->parameters.size()) {
        return RACK_VST3_ERROR_INVALID_PARAM;
    }

    // Clamp normalized value to 0.0-1.0
    // VST3 uses normalized parameter values (0.0-1.0 range)
    // This matches AudioUnit behavior for consistency across plugin formats
    if (value < 0.0f) value = 0.0f;
    if (value > 1.0f) value = 1.0f;

    ParamID param_id = plugin->parameters[index].id;

    // Set parameter value on controller (for UI reflection)
    plugin->controller->setParamNormalized(param_id, value);

    // Queue parameter change for component notification in next process() call
    // This ensures the component receives the parameter change properly
    int32 queue_index = 0;
    IParamValueQueue* queue = plugin->input_param_changes.addParameterData(param_id, queue_index);
    if (queue) {
        // Add parameter change at sample offset 0 (beginning of next buffer)
        int32 point_index = 0;
        queue->addPoint(0, value, point_index);
    }

    return RACK_VST3_OK;
}

int rack_vst3_plugin_parameter_info(
    RackVST3Plugin* plugin,
    uint32_t index,
    char* name,
    size_t name_size,
    float* min,
    float* max,
    float* default_value,
    char* unit,
    size_t unit_size)
{
    if (!plugin || !plugin->controller || !name || name_size == 0) {
        return RACK_VST3_ERROR_INVALID_PARAM;
    }

    if (index >= plugin->parameters.size()) {
        return RACK_VST3_ERROR_INVALID_PARAM;
    }

    const auto& param_info = plugin->parameters[index];

    // Name
    strncpy(name, param_info.title.c_str(), name_size - 1);
    name[name_size - 1] = '\0';

    // Min/max/default
    if (min) *min = static_cast<float>(param_info.min_value);
    if (max) *max = static_cast<float>(param_info.max_value);
    if (default_value) *default_value = static_cast<float>(param_info.default_value);

    // Unit
    if (unit && unit_size > 0) {
        strncpy(unit, param_info.units.c_str(), unit_size - 1);
        unit[unit_size - 1] = '\0';
    }

    return RACK_VST3_OK;
}

// ============================================================================
// Preset Management (Stub - TODO: Implement)
// ============================================================================

int rack_vst3_plugin_get_preset_count(RackVST3Plugin* plugin) {
    if (!plugin || !plugin->initialized) {
        return 0;
    }
    return static_cast<int>(plugin->presets.size());
}

int rack_vst3_plugin_get_preset_info(
    RackVST3Plugin* plugin,
    uint32_t index,
    char* name,
    size_t name_size,
    int32_t* preset_number)
{
    if (!plugin || !plugin->initialized || !name || name_size == 0) {
        return RACK_VST3_ERROR_INVALID_PARAM;
    }

    if (index >= plugin->presets.size()) {
        return RACK_VST3_ERROR_NOT_FOUND;
    }

    const auto& preset = plugin->presets[index];

    // Copy name
    strncpy(name, preset.name.c_str(), name_size - 1);
    name[name_size - 1] = '\0';

    // Preset number is just the index
    if (preset_number) {
        *preset_number = static_cast<int32_t>(index);
    }

    return RACK_VST3_OK;
}

int rack_vst3_plugin_load_preset(RackVST3Plugin* plugin, int32_t preset_number) {
    if (!plugin || !plugin->initialized || !plugin->controller) {
        return RACK_VST3_ERROR_NOT_INITIALIZED;
    }

    if (preset_number < 0 || preset_number >= static_cast<int32_t>(plugin->presets.size())) {
        return RACK_VST3_ERROR_NOT_FOUND;
    }

    const auto& preset = plugin->presets[preset_number];

    // VST3 preset loading is complex - requires IProgramListData interface
    // Get IProgramListData from IUnitInfo
    IPtr<IUnitInfo> unit_info = U::cast<IUnitInfo>(plugin->controller);
    if (!unit_info) {
        return RACK_VST3_ERROR_GENERIC;
    }

    // Try to get preset data using IProgramListData
    IPtr<IProgramListData> program_data = U::cast<IProgramListData>(unit_info);
    if (program_data) {
        // Create stream to receive preset data
        // IPtr<MemoryStream>(new MemoryStream(), false) explanation:
        //   - new MemoryStream() creates object with refCount=1 (COM convention)
        //   - IPtr(..., false) takes ownership WITHOUT calling addRef() (false = don't addRef)
        //   - IPtr destructor calls release() when going out of scope
        //   - This ensures cleanup on ALL code paths (success, error, early return)
        IPtr<MemoryStream> stream(new MemoryStream(), false);

        // Get program data
        tresult result = program_data->getProgramData(preset.program_list_id, preset.program_index, stream);
        if (result == kResultOk) {
            // Reset stream and apply the preset data
            stream->seek(0, IBStream::kIBSeekSet, nullptr);
            result = program_data->setProgramData(preset.program_list_id, preset.program_index, stream);

            if (result == kResultOk) {
                return RACK_VST3_OK;
            }
        }
        // IPtr automatically releases stream on scope exit
    }

    // Fallback 1: Try to find and set a "program" parameter
    // Some plugins expose preset selection as a regular parameter
    // Only use discrete/list parameters to avoid false positives
    int32 param_count = plugin->controller->getParameterCount();
    for (int32 i = 0; i < param_count; i++) {
        Vst::ParameterInfo param_info;
        if (plugin->controller->getParameterInfo(i, param_info) != kResultOk) {
            continue;
        }

        // Only consider discrete parameters (stepCount > 0) or parameters with kIsProgramChange flag
        bool is_discrete = param_info.stepCount > 0;
        bool is_program_change = (param_info.flags & ParameterInfo::kIsProgramChange) != 0;

        if (!is_discrete && !is_program_change) {
            continue; // Skip continuous parameters without program change flag
        }

        // Convert parameter title to UTF-8 and lowercase for comparison
        std::string param_title = utf16_to_utf8(param_info.title);
        std::transform(param_title.begin(), param_title.end(), param_title.begin(),
                      [](unsigned char c) { return std::tolower(c); });

        // More specific matching to reduce false positives:
        // - Must be discrete or marked as program change
        // - Title must contain complete words "program", "preset", or "patch"
        // - Check for word boundaries to avoid matching "programming", "unpresettable", etc.
        bool is_program_param = false;
        if (is_program_change) {
            // Explicitly marked as program change - always use
            is_program_param = true;
        } else {
            // Check for specific keywords as complete words with word boundaries
            // We need to search for each keyword separately, not use find_first_of
            const char* keywords[] = {"program", "preset", "patch"};
            const size_t keyword_lengths[] = {7, 6, 5};

            for (size_t k = 0; k < 3; ++k) {
                const char* keyword = keywords[k];
                size_t keyword_len = keyword_lengths[k];
                size_t pos = 0;

                while ((pos = param_title.find(keyword, pos)) != std::string::npos) {
                    // Check word boundaries
                    bool start_ok = (pos == 0 || !std::isalnum(param_title[pos - 1]));
                    bool end_ok = (pos + keyword_len >= param_title.length() ||
                                  !std::isalnum(param_title[pos + keyword_len]));

                    if (start_ok && end_ok) {
                        is_program_param = true;
                        break;
                    }
                    pos++;
                }

                if (is_program_param) {
                    break; // Found a match, stop searching
                }
            }
        }

        if (is_program_param) {
            // Verify program_index is within valid range
            if (preset.program_index > param_info.stepCount) {
                continue; // Index out of range for this parameter
            }

            // Map program_index to normalized value
            float normalized_value = static_cast<float>(preset.program_index) /
                                    static_cast<float>(param_info.stepCount);

            // Clamp to 0.0-1.0 range
            normalized_value = std::max(0.0f, std::min(1.0f, normalized_value));

            // Set the parameter
            ParamID param_id = param_info.id;
            if (plugin->controller->setParamNormalized(param_id, normalized_value) == kResultOk) {
                // Queue the parameter change for the processor
                int32 queue_index = 0;
                IParamValueQueue* queue = plugin->input_param_changes.addParameterData(param_id, queue_index);
                if (queue) {
                    int32 point_index = 0;
                    queue->addPoint(0, normalized_value, point_index);
                }

                // Successfully loaded via parameter-based fallback
                return RACK_VST3_OK;
            }
        }
    }

    // Fallback 2: Try using IUnitInfo to select the unit containing this program
    // Some plugins may respond to unit selection by loading the first program in that unit
    int32 unit_count = unit_info->getUnitCount();
    for (int32 i = 0; i < unit_count; i++) {
        UnitInfo unit_info_struct;
        if (unit_info->getUnitInfo(i, unit_info_struct) == kResultOk) {
            // Check if this unit's program list matches our preset
            if (unit_info_struct.programListId == preset.program_list_id) {
                // Try to select this unit (might trigger program load)
                tresult result = unit_info->selectUnit(unit_info_struct.id);
                if (result == kResultOk) {
                    // Unit selected - this might have loaded a program
                    // We can't verify, so return success as best effort
                    return RACK_VST3_OK;
                }
            }
        }
    }

    // No fallback succeeded - plugin doesn't support programmatic preset loading
    // This is a plugin limitation, not a runtime error
    return RACK_VST3_ERROR_NOT_SUPPORTED;
}

int rack_vst3_plugin_get_state_size(RackVST3Plugin* plugin) {
    if (!plugin || !plugin->component) {
        return 0;
    }

    // VST3 doesn't provide a query method for state size
    // We need to actually serialize the state to determine the size
    // This is done once for buffer allocation - worth the cost for accuracy

    // Create temporary memory stream for size calculation
    IPtr<MemoryStream> stream(new MemoryStream(), false);

    // Reserve space for component state size marker
    uint32_t size_marker_placeholder = 0;
    stream->write(&size_marker_placeholder, sizeof(size_marker_placeholder), nullptr);

    // Record position before component state
    int64 component_start_pos = 0;
    stream->tell(&component_start_pos);

    // Get component state
    tresult result = plugin->component->getState(stream);
    if (result != kResultOk) {
        // State serialization failed - return a safe default
        return 1024 * 1024;  // 1MB fallback
    }

    // Record position after component state
    int64 component_end_pos = 0;
    stream->tell(&component_end_pos);

    // Get controller state if separate controller
    if (plugin->controller && reinterpret_cast<void*>(plugin->controller.get()) != reinterpret_cast<void*>(plugin->component.get())) {
        result = plugin->controller->getState(stream);
        if (result != kResultOk) {
            // Controller state failed - return component state size only
            return static_cast<int>(stream->getSize());
        }
    }

    // Return actual state size
    // This avoids the retry pattern - user gets correct size on first call
    return static_cast<int>(stream->getSize());
}

int rack_vst3_plugin_get_state(RackVST3Plugin* plugin, uint8_t* data, size_t* size) {
    if (!plugin || !data || !size || !plugin->component) {
        return RACK_VST3_ERROR_INVALID_PARAM;
    }

    if (*size == 0) {
        return RACK_VST3_ERROR_INVALID_PARAM;
    }

    // Create memory stream for state serialization
    // IPtr ensures automatic cleanup on ALL code paths (success, error, buffer size check failure)
    IPtr<MemoryStream> stream(new MemoryStream(), false);

    // Reserve space for component state size marker (write it later)
    uint32_t size_marker_placeholder = 0;
    stream->write(&size_marker_placeholder, sizeof(size_marker_placeholder), nullptr);

    // Record position before component state
    int64 component_start_pos = 0;
    stream->tell(&component_start_pos);

    // Get component state
    tresult result = plugin->component->getState(stream);
    if (result != kResultOk) {
        return RACK_VST3_ERROR_GENERIC;
    }

    // Record position after component state (= size of component state)
    int64 component_end_pos = 0;
    stream->tell(&component_end_pos);
    uint32_t component_state_size = static_cast<uint32_t>(component_end_pos - component_start_pos);

    // Write component state size marker at the beginning
    stream->seek(0, IBStream::kIBSeekSet, nullptr);
    stream->write(&component_state_size, sizeof(component_state_size), nullptr);

    // Seek back to end to append controller state
    stream->seek(component_end_pos, IBStream::kIBSeekSet, nullptr);

    // Get controller state if separate controller
    if (plugin->controller && reinterpret_cast<void*>(plugin->controller.get()) != reinterpret_cast<void*>(plugin->component.get())) {
        result = plugin->controller->getState(stream);
        if (result != kResultOk) {
            return RACK_VST3_ERROR_GENERIC;
        }
    }

    // Copy to output buffer
    // Note: MemoryStream grows dynamically - no fixed limit, can't overflow
    // get_state_size() returns the actual size, so this should match
    // However, we still check in case the state changed between calls
    size_t state_size = stream->getSize();
    if (state_size > *size) {
        *size = state_size;  // Return required size for caller to retry
        return RACK_VST3_ERROR_INVALID_PARAM;
    }

    memcpy(data, stream->getData().data(), state_size);
    *size = state_size;
    // IPtr automatically releases stream on scope exit

    return RACK_VST3_OK;
}

int rack_vst3_plugin_set_state(RackVST3Plugin* plugin, const uint8_t* data, size_t size) {
    if (!plugin || !data || size == 0 || !plugin->component) {
        return RACK_VST3_ERROR_INVALID_PARAM;
    }

    // Create memory stream from data (IPtr provides RAII cleanup)
    IPtr<MemoryStream> stream(new MemoryStream(data, size), false);

    // Read component state size marker first (written at position 0 during serialization)
    uint32_t component_state_size = 0;
    int32 bytes_read = 0;
    tresult result = stream->read(&component_state_size, sizeof(component_state_size), &bytes_read);

    if (result != kResultOk || bytes_read != sizeof(component_state_size)) {
        return RACK_VST3_ERROR_GENERIC;
    }

    // Set component state (reads from current position, right after size marker)
    result = plugin->component->setState(stream);
    if (result != kResultOk) {
        return RACK_VST3_ERROR_GENERIC;
    }

    // Set controller state if separate controller
    if (plugin->controller && reinterpret_cast<void*>(plugin->controller.get()) != reinterpret_cast<void*>(plugin->component.get())) {
        // Stream is now positioned right after component state
        // Controller state follows immediately
        result = plugin->controller->setState(stream);
        if (result != kResultOk) {
            return RACK_VST3_ERROR_GENERIC;
        }
    }

    // IPtr automatically releases stream on scope exit
    return RACK_VST3_OK;
}

// ============================================================================
// MIDI API
// ============================================================================

int rack_vst3_plugin_send_midi(
    RackVST3Plugin* plugin,
    const RackVST3MidiEvent* events,
    uint32_t event_count)
{
    if (!plugin || !plugin->initialized) {
        return RACK_VST3_ERROR_NOT_INITIALIZED;
    }

    // Null events array is only valid if event_count is 0
    if (!events && event_count > 0) {
        return RACK_VST3_ERROR_INVALID_PARAM;
    }

    // Early return for zero events (valid - nothing to do)
    if (event_count == 0) {
        return RACK_VST3_OK;
    }

    // Convert MIDI events to VST3 events
    for (uint32_t i = 0; i < event_count; ++i) {
        const auto& midi_event = events[i];

        Event vst3_event;
        memset(&vst3_event, 0, sizeof(Event));
        vst3_event.sampleOffset = midi_event.sample_offset;
        vst3_event.busIndex = 0;

        uint8_t status = midi_event.status & 0xF0;

        switch (status) {
            case 0x90:  // Note On
                vst3_event.type = Event::kNoteOnEvent;
                vst3_event.noteOn.channel = midi_event.channel;
                vst3_event.noteOn.pitch = midi_event.data1;
                vst3_event.noteOn.velocity = static_cast<float>(midi_event.data2) / 127.0f;
                vst3_event.noteOn.noteId = -1;  // Not specified
                plugin->input_events.addEvent(vst3_event);
                break;

            case 0x80:  // Note Off
                vst3_event.type = Event::kNoteOffEvent;
                vst3_event.noteOff.channel = midi_event.channel;
                vst3_event.noteOff.pitch = midi_event.data1;
                vst3_event.noteOff.velocity = static_cast<float>(midi_event.data2) / 127.0f;
                vst3_event.noteOff.noteId = -1;  // Not specified
                plugin->input_events.addEvent(vst3_event);
                break;

            case 0xA0:  // Polyphonic Key Pressure (Aftertouch)
                vst3_event.type = Event::kPolyPressureEvent;
                vst3_event.polyPressure.channel = midi_event.channel;
                vst3_event.polyPressure.pitch = midi_event.data1;
                vst3_event.polyPressure.pressure = static_cast<float>(midi_event.data2) / 127.0f;
                plugin->input_events.addEvent(vst3_event);
                break;

            case 0xB0:  // Control Change
                // Use LegacyMIDICCOutEvent for CC messages
                // This is the standard VST3 approach for MIDI CC data
                vst3_event.type = Event::kLegacyMIDICCOutEvent;
                vst3_event.midiCCOut.channel = midi_event.channel;
                vst3_event.midiCCOut.controlNumber = midi_event.data1;
                vst3_event.midiCCOut.value = midi_event.data2;
                vst3_event.midiCCOut.value2 = 0;
                plugin->input_events.addEvent(vst3_event);
                break;

            case 0xC0:  // Program Change
                // VST3 doesn't have a dedicated program change event type
                // Use LegacyMIDICCOutEvent with controlNumber >= 0x80 for non-CC MIDI
                // Note: Not all plugins may support this encoding
                vst3_event.type = Event::kLegacyMIDICCOutEvent;
                vst3_event.midiCCOut.channel = midi_event.channel;
                vst3_event.midiCCOut.controlNumber = 0x80;  // >= 0x80 indicates non-CC MIDI
                vst3_event.midiCCOut.value = midi_event.data1;
                vst3_event.midiCCOut.value2 = 0;
                plugin->input_events.addEvent(vst3_event);
                break;

            case 0xD0:  // Channel Pressure (Aftertouch)
                // VST3 doesn't have a dedicated channel pressure event type
                // Use LegacyMIDICCOutEvent with controlNumber >= 0x80 for non-CC MIDI
                // Note: Not all plugins may support this encoding
                vst3_event.type = Event::kLegacyMIDICCOutEvent;
                vst3_event.midiCCOut.channel = midi_event.channel;
                vst3_event.midiCCOut.controlNumber = 0x81;  // >= 0x80 indicates non-CC MIDI
                vst3_event.midiCCOut.value = midi_event.data1;
                vst3_event.midiCCOut.value2 = 0;
                plugin->input_events.addEvent(vst3_event);
                break;

            case 0xE0: {  // Pitch Bend
                // VST3 doesn't have a dedicated pitch bend event type
                // Use LegacyMIDICCOutEvent with controlNumber >= 0x80 for non-CC MIDI
                // Note: Not all plugins may support this encoding
                // The plugin should interpret value (LSB) and value2 (MSB) as 14-bit pitch bend
                vst3_event.type = Event::kLegacyMIDICCOutEvent;
                vst3_event.midiCCOut.channel = midi_event.channel;
                vst3_event.midiCCOut.controlNumber = 0x82;  // >= 0x80 indicates non-CC MIDI
                vst3_event.midiCCOut.value = midi_event.data1;   // LSB
                vst3_event.midiCCOut.value2 = midi_event.data2;  // MSB
                plugin->input_events.addEvent(vst3_event);
                break;
            }

            default:
                // Unknown MIDI event - skip it
                continue;
        }
    }

    return RACK_VST3_OK;
}

// ============================================================================
// Native Editor Window API (Windows Win32 HWND + IPlugView / IPlugFrame)
// ============================================================================

struct RackVST3Gui {
    std::shared_ptr<EditorBridge> bridge;
};

#ifdef _WIN32
static std::wstring utf8_to_wstring(const std::string& utf8) {
    if (utf8.empty()) {
        return L"VST3 Plugin";
    }
    int len = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    if (len <= 1) {
        return L"VST3 Plugin";
    }
    std::wstring out(static_cast<size_t>(len - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, &out[0], len);
    return out;
}

class RackPlugFrame : public IPlugFrame {
public:
    explicit RackPlugFrame(HWND hwnd) : hwnd_(hwnd) {
        FUNKNOWN_CTOR
    }
    virtual ~RackPlugFrame() {
        FUNKNOWN_DTOR
    }

    DECLARE_FUNKNOWN_METHODS

    void detach() { hwnd_ = nullptr; }

    tresult PLUGIN_API resizeView(IPlugView* view, ViewRect* newSize) override {
        if (!hwnd_ || !IsWindow(hwnd_) || !newSize || !view) {
            return kInvalidArgument;
        }
        int width = newSize->getWidth();
        int height = newSize->getHeight();
        if (width <= 0 || height <= 0) {
            return kInvalidArgument;
        }
        RECT rc = {0, 0, width, height};
        DWORD style = static_cast<DWORD>(GetWindowLongPtrW(hwnd_, GWL_STYLE));
        DWORD ex_style = static_cast<DWORD>(GetWindowLongPtrW(hwnd_, GWL_EXSTYLE));
        AdjustWindowRectEx(&rc, style, FALSE, ex_style);

        resizing_ = true;
        SetWindowPos(
            hwnd_,
            nullptr,
            0,
            0,
            rc.right - rc.left,
            rc.bottom - rc.top,
            SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE
        );
        resizing_ = false;
        view->onSize(newSize);
        return kResultOk;
    }

    bool is_resizing() const { return resizing_; }

private:
    HWND hwnd_;
    bool resizing_ = false;
};

IMPLEMENT_REFCOUNT(RackPlugFrame)

tresult PLUGIN_API RackPlugFrame::queryInterface(const TUID _iid, void** obj) {
    QUERY_INTERFACE(_iid, obj, FUnknown::iid, IPlugFrame)
    QUERY_INTERFACE(_iid, obj, IPlugFrame::iid, IPlugFrame)
    *obj = nullptr;
    return kNoInterface;
}

struct EditorWndContext {
    std::shared_ptr<EditorBridge> bridge;
    IPtr<IEditController> controller;
    IPtr<IPlugView> view;
    IPtr<RackPlugFrame> frame;
    bool removed = false;
};

static void detach_editor_view(EditorWndContext* ctx) {
    if (!ctx || ctx->removed) {
        return;
    }
    ctx->removed = true;
    if (ctx->frame) {
        ctx->frame->detach();
    }
    if (ctx->view) {
        // VST3 spec: call removed() BEFORE clearing the plug frame and releasing the view.
        ctx->view->removed();
        ctx->view->setFrame(nullptr);
    }
    ctx->view = nullptr;
    ctx->frame = nullptr;
    ctx->controller = nullptr;
}

static LRESULT CALLBACK rack_vst3_wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    auto* ctx = reinterpret_cast<EditorWndContext*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_SIZE:
            if (ctx && !ctx->removed && ctx->view && ctx->frame && !ctx->frame->is_resizing()
                && wparam != SIZE_MINIMIZED) {
                int w = LOWORD(lparam);
                int h = HIWORD(lparam);
                if (w > 0 && h > 0) {
                    ViewRect vr(0, 0, w, h);
                    ctx->view->onSize(&vr);
                }
            }
            return 0;
        case WM_CLOSE:
            detach_editor_view(ctx);
            DestroyWindow(hwnd);
            return 0;
        case WM_NCDESTROY:
            if (ctx) {
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                if (ctx->bridge) {
                    std::lock_guard<std::mutex> lk(ctx->bridge->state_mutex);
                    if (ctx->bridge->hwnd == hwnd) {
                        ctx->bridge->hwnd = nullptr;
                        ctx->bridge->ui_thread_id = 0;
                        ctx->bridge->editor_open.store(false, std::memory_order_release);
                    }
                }
                detach_editor_view(ctx);
                delete ctx;
            }
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        default:
            return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
}

static bool ensure_editor_window_class() {
    static std::once_flag once;
    static bool registered = false;
    std::call_once(once, []() {
        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(WNDCLASSEXW);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = rack_vst3_wnd_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        wc.lpszClassName = L"RackVST3EditorWindowClass";
        registered = (RegisterClassExW(&wc) != 0) || (GetLastError() == ERROR_CLASS_ALREADY_EXISTS);
    });
    return registered;
}
#endif

RackVST3Gui* rack_vst3_plugin_create_gui_handle(RackVST3Plugin* plugin, const char* title) {
    if (!plugin || !plugin->editor_bridge) {
        return nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(plugin->editor_bridge->state_mutex);
        if (title && title[0] != '\0') {
            plugin->editor_bridge->title = title;
        }
    }
    auto* gui = new (std::nothrow) RackVST3Gui();
    if (!gui) {
        return nullptr;
    }
    gui->bridge = plugin->editor_bridge;
    return gui;
}

// Opens a modeless Win32 VST3 editor window directly on the caller's main UI thread
// so the host's existing Win32 message loop (e.g. winit/eframe) pumps all plugin UI events.
int rack_vst3_gui_open(RackVST3Gui* gui) {
    if (!gui || !gui->bridge) {
        return RACK_VST3_ERROR_INVALID_PARAM;
    }
#ifdef _WIN32
    auto bridge = gui->bridge;
    IPtr<IEditController> controller;
    std::string title;
    {
        std::lock_guard<std::mutex> lock(bridge->state_mutex);
        if (!bridge->alive || !bridge->controller) {
            return RACK_VST3_ERROR_NOT_INITIALIZED;
        }
        if (bridge->hwnd != nullptr && IsWindow(bridge->hwnd)) {
            ShowWindow(bridge->hwnd, SW_RESTORE);
            SetForegroundWindow(bridge->hwnd);
            return RACK_VST3_OK;
        }
        controller = bridge->controller;
        title = bridge->title;
    }

    if (!ensure_editor_window_class()) {
        return RACK_VST3_ERROR_GENERIC;
    }

    // Ensure STA/OLE is initialized on this UI thread (no-op if winit already called OleInitialize).
    (void)OleInitialize(nullptr);

    IPtr<IPlugView> view(owned(controller->createView(ViewType::kEditor)));
    if (!view || view->isPlatformTypeSupported(kPlatformTypeHWND) != kResultTrue) {
        return RACK_VST3_ERROR_NOT_SUPPORTED;
    }

    ViewRect vr(0, 0, 800, 600);
    if (view->getSize(&vr) != kResultOk || vr.getWidth() <= 0 || vr.getHeight() <= 0) {
        vr = ViewRect(0, 0, 800, 600);
    }
    bool can_resize = (view->canResize() == kResultTrue);
    DWORD style = can_resize
        ? WS_OVERLAPPEDWINDOW
        : (WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX);
    RECT rc = {0, 0, vr.getWidth(), vr.getHeight()};
    AdjustWindowRectEx(&rc, style, FALSE, 0);

    std::wstring wtitle = utf8_to_wstring(title);
    HWND hwnd = CreateWindowExW(
        0,
        L"RackVST3EditorWindowClass",
        wtitle.c_str(),
        style,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        rc.right - rc.left,
        rc.bottom - rc.top,
        nullptr,
        nullptr,
        GetModuleHandleW(nullptr),
        nullptr
    );
    if (!hwnd) {
        return RACK_VST3_ERROR_GENERIC;
    }

    IPtr<RackPlugFrame> frame(new RackPlugFrame(hwnd), false);
    auto* ctx = new (std::nothrow) EditorWndContext();
    if (!ctx) {
        DestroyWindow(hwnd);
        return RACK_VST3_ERROR_GENERIC;
    }
    ctx->bridge = bridge;
    ctx->controller = controller;
    ctx->view = view;
    ctx->frame = frame;
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(ctx));

    view->setFrame(frame);
    if (view->attached(static_cast<void*>(hwnd), kPlatformTypeHWND) != kResultOk) {
        ctx->removed = true;
        view->setFrame(nullptr);
        DestroyWindow(hwnd);
        return RACK_VST3_ERROR_GENERIC;
    }

    {
        std::lock_guard<std::mutex> lk(bridge->state_mutex);
        bridge->hwnd = hwnd;
        bridge->ui_thread_id = GetCurrentThreadId();
        bridge->editor_open.store(true, std::memory_order_release);
    }

    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    SetForegroundWindow(hwnd);
    return RACK_VST3_OK;
#else
    return RACK_VST3_ERROR_NOT_SUPPORTED;
#endif
}

void rack_vst3_gui_pump_events(void) {
#ifdef _WIN32
    MSG msg = {};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
#endif
}

void rack_vst3_gui_close(RackVST3Gui* gui) {
    if (!gui || !gui->bridge) {
        return;
    }
    close_editor_bridge(*gui->bridge);
}

int rack_vst3_gui_is_open(RackVST3Gui* gui) {
    if (!gui || !gui->bridge) {
        return 0;
    }
    return gui->bridge->editor_open.load(std::memory_order_acquire) ? 1 : 0;
}

int rack_vst3_gui_drain_param_updates(
    RackVST3Gui* gui,
    uint32_t* out_indices,
    float* out_values,
    size_t max_count)
{
    if (!gui || !gui->bridge || !out_indices || !out_values || max_count == 0) {
        return RACK_VST3_ERROR_INVALID_PARAM;
    }
    std::lock_guard<std::mutex> lock(gui->bridge->ui_sync_mutex);
    auto& updates = gui->bridge->ui_param_updates;
    size_t n = std::min(updates.size(), max_count);
    for (size_t i = 0; i < n; ++i) {
        out_indices[i] = updates[i].first;
        out_values[i] = updates[i].second;
    }
    updates.erase(updates.begin(), updates.begin() + static_cast<std::ptrdiff_t>(n));
    return static_cast<int>(n);
}

int rack_vst3_gui_get_state(RackVST3Gui* gui, uint8_t** out_data, size_t* out_size) {
    if (!gui || !gui->bridge || !out_data || !out_size) {
        return RACK_VST3_ERROR_INVALID_PARAM;
    }
    *out_data = nullptr;
    *out_size = 0;

    IPtr<IComponent> component;
    IPtr<IEditController> controller;
    {
        std::lock_guard<std::mutex> lock(gui->bridge->state_mutex);
        if (!gui->bridge->alive || !gui->bridge->component) {
            return RACK_VST3_ERROR_NOT_INITIALIZED;
        }
        component = gui->bridge->component;
        controller = gui->bridge->controller;
    }

    IPtr<MemoryStream> stream(new MemoryStream(), false);
    uint32_t size_marker_placeholder = 0;
    stream->write(&size_marker_placeholder, sizeof(size_marker_placeholder), nullptr);

    int64 component_start_pos = 0;
    stream->tell(&component_start_pos);

    if (component->getState(stream) != kResultOk) {
        return RACK_VST3_ERROR_GENERIC;
    }

    int64 component_end_pos = 0;
    stream->tell(&component_end_pos);
    uint32_t component_state_size = static_cast<uint32_t>(component_end_pos - component_start_pos);

    stream->seek(0, IBStream::kIBSeekSet, nullptr);
    stream->write(&component_state_size, sizeof(component_state_size), nullptr);
    stream->seek(component_end_pos, IBStream::kIBSeekSet, nullptr);

    if (controller && reinterpret_cast<void*>(controller.get()) != reinterpret_cast<void*>(component.get())) {
        if (controller->getState(stream) != kResultOk) {
            return RACK_VST3_ERROR_GENERIC;
        }
    }

    size_t total = stream->getSize();
    if (total == 0) {
        return RACK_VST3_ERROR_GENERIC;
    }
    auto* buf = new (std::nothrow) uint8_t[total];
    if (!buf) {
        return RACK_VST3_ERROR_GENERIC;
    }
    memcpy(buf, stream->getData().data(), total);
    *out_data = buf;
    *out_size = total;
    return RACK_VST3_OK;
}

void rack_vst3_gui_free_state_buf(uint8_t* data) {
    delete[] data;
}

void rack_vst3_gui_free(RackVST3Gui* gui) {
    delete gui;
}
