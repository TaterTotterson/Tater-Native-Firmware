#include "wake_engine.h"

#if defined(TATER_ROOM_VERIFIER_ENABLED)
#include "room_verifier/observe.h"
#include "room_verifier/assets.h"
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <strings.h>

#include "esp_crt_bundle.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"
#include "tensorflow/lite/c/common.h"
#include "tensorflow/lite/micro/micro_allocator.h"
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/micro/micro_resource_variable.h"
#include "tensorflow/lite/schema/schema_generated.h"

extern "C" {
#include "board.h"
#include "audio_i2s.h"
#include "atom_model_store.h"
#include "cache_storage.h"
#include "frontend.h"
#include "frontend_util.h"
#include "native_settings.h"
#if defined(TATER_ROOM_VERIFIER_ENABLED)
#include "network_manager.h"
#endif
#include "ota_update.h"
#include "playback.h"
#include "tater_protocol.h"
#include "task_cleanup.h"
#include "wake_boundary_policy.h"
#include "wake_detection_policy.h"
#include "wake_model_assets.h"
#include "wake_model_policy.h"
#include "wake_sound_assets.h"
}

namespace {

bool s_setup_diagnostics = false;
#if TATER_BOARD_ATOM_ECHO
bool s_atom_boundary_validated = false;
size_t s_atom_boundary_arena_used = 0;
std::atomic<bool> s_atom_capture_suspended{false};
std::atomic<bool> s_atom_playback_hold{false};
std::atomic<bool> s_atom_inference_busy{false};
std::atomic<bool> s_atom_restore_pending{false};
bool s_atom_memory_restoring = false;
int64_t s_atom_restore_after_us = 0;
StaticTask_t s_atom_boundary_task_buffer;
StackType_t s_atom_boundary_task_stack[8192];
TaskHandle_t s_atom_boundary_task;
void *s_atom_boundary_request;
#endif

constexpr char TAG[] = "tater_wake";
constexpr int kAudioSampleRate = 16000;
constexpr int kFeatureDurationMs = 30;
constexpr int kFeatureStepMs = 10;
constexpr int kFeatureSize = 40;
constexpr int kWakeInputFeatureFrames = 2;
constexpr int kWakeInputElements = kWakeInputFeatureFrames * kFeatureSize;
constexpr int kMaxSlidingWindow = 10;
constexpr int64_t kCloseMissConfirmationDelayUs = TATER_BOARD_ATOM_ECHO ? 300000 : 900000;
constexpr int64_t kCloseMissUploadCooldownUs = 10000000;
constexpr size_t kWakeArenaSize = TATER_BOARD_ATOM_ECHO ? 40 * 1024 : 192 * 1024;
constexpr size_t kBoundaryArenaSize = TATER_BOARD_ATOM_ECHO ? 40 * 1024 : 64 * 1024;
constexpr float kBoundaryDefaultThreshold = 0.64f;
constexpr int kBoundaryDefaultSearchBeforeMs = 700;
constexpr int kBoundaryDefaultSearchAfterMs = 120;
constexpr int kBoundaryDefaultEndpointOffsetMs = 0;
constexpr int kBoundaryMinimumReplayMs = 1500;
constexpr int kBoundaryReplayWarmupMs = 500;
constexpr int kBoundaryCommandGuardMs = 80;
constexpr size_t kBoundaryTransportMinimumSamples = kAudioSampleRate / 2;
constexpr size_t kBoundaryTransportPreMarkerSamples = kAudioSampleRate / 4;
constexpr int kWakeResourceVariableCount = 8;
constexpr float kFilterbankLowerBandLimit = 125.0f;
constexpr float kFilterbankUpperBandLimit = 7500.0f;
constexpr int kNoiseReductionSmoothingBits = 10;
constexpr float kNoiseReductionEvenSmoothing = 0.025f;
constexpr float kNoiseReductionOddSmoothing = 0.06f;
constexpr float kNoiseReductionMinSignalRemaining = 0.05f;
constexpr bool kPcanGainControlEnablePcan = true;
constexpr float kPcanGainControlStrength = 0.95f;
constexpr float kPcanGainControlOffset = 80.0f;
constexpr int kPcanGainControlGainBits = 21;
constexpr bool kLogScaleEnableLog = true;
constexpr int kLogScaleScaleShift = 6;
constexpr int32_t kFrontendValueScale = 256;
constexpr int32_t kFrontendValueDiv = 666;
constexpr size_t kWakeManifestMaxBytes = 16 * 1024;
constexpr size_t kWakeDownloadedModelMaxBytes = 512 * 1024;
constexpr size_t kWakeDownloadedSoundMaxBytes = 512 * 1024;
constexpr int64_t kWakeDownloadStaleUs = 30000000;
constexpr int64_t kWakeDownloadRetryDelayUs = 5000000;
constexpr size_t kCaptureBufferSamples = kAudioSampleRate * (TATER_BOARD_ATOM_ECHO ? 2 : 3);
constexpr size_t kCaptureUploadBufferSize = 2048;
// IDF's HTTP client owns these malloc() buffers. Put them above the configured
// internal-allocation cutoff so they prefer PSRAM, independently of write chunks.
#ifndef CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL
#define CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL 0
#endif
constexpr size_t kCaptureHttpBufferSize =
    CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL >= kCaptureUploadBufferSize
        ? CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL + 1 : kCaptureUploadBufferSize;
constexpr int kCaptureUploadTimeoutMs = 1500;
constexpr int64_t kCaptureUploadIdleUs = 2000000;
constexpr int64_t kCaptureUploadMaxAgeUs = 60000000;
constexpr int64_t kCaptureUploadRetryUs = 5000000;
constexpr char kCaptureUploadPath[] = "/api/upload_captured_audio_raw";
constexpr char kWakeModelCacheMetaPath[] = "/spiffs/wake_model.json";
constexpr char kWakeModelCacheDataPath[] = "/spiffs/wake_model.tflite";
constexpr char kWakeBoundaryCacheDataPath[] = "/spiffs/wake_boundary.tflite";
#if defined(TATER_ROOM_VERIFIER_ENABLED)
constexpr char kWakeVerifierCachePath[] = "/spiffs/wake_verifier.json";
constexpr float kTrainedBoundaryThreshold = 0.60f;
#endif
constexpr char kWakeSoundCacheMetaPath[] = "/spiffs/wake_sound.json";
constexpr char kWakeSoundCacheDataPath[] = "/spiffs/wake_sound.wav";

using WakeOpResolver = tflite::MicroMutableOpResolver<14>;

void free_custom_model_bytes(uint8_t *data)
{
#if TATER_BOARD_ATOM_ECHO
    // Atom models are mapped from its dedicated flash cache.
    (void)data;
#else
    heap_caps_free(data);
#endif
}

struct DownloadedWakeModel {
    uint8_t *data;
    size_t size;
    uint8_t *boundary_data;
    size_t boundary_size;
    char id[32];
    char label[48];
    char source_url[256];
    char model_url[256];
    char model_sha256[65];
    size_t expected_model_size;
    char boundary_model_url[256];
    char boundary_sha256[65];
    size_t expected_boundary_size;
    bool has_boundary;
    float boundary_threshold;
    int boundary_search_before_ms;
    int boundary_search_after_ms;
    int boundary_endpoint_offset_ms;
#if defined(TATER_ROOM_VERIFIER_ENABLED)
    char verifier_url[256];
    char verifier_sha256[65];
    size_t verifier_size;
    tater_verifier::Profile *verifier_profile;
    bool refresh_verifier;
#endif
};

struct DownloadedWakeModelDeleter {
    void operator()(DownloadedWakeModel *model) const
    {
        if (model) {
            free_custom_model_bytes(model->data);
            free_custom_model_bytes(model->boundary_data);
#if defined(TATER_ROOM_VERIFIER_ENABLED)
            heap_caps_free(model->verifier_profile);
#endif
            heap_caps_free(model);
        }
    }
};

using DownloadedWakeModelPtr = std::unique_ptr<DownloadedWakeModel, DownloadedWakeModelDeleter>;

DownloadedWakeModelPtr allocate_downloaded_wake_model()
{
    // Activation runs on the audio task. Keep metadata and untransferred buffers off its stack.
    auto *metadata = static_cast<DownloadedWakeModel *>(
        heap_caps_calloc(1, sizeof(DownloadedWakeModel), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
#if TATER_BOARD_ATOM_ECHO
    if (!metadata) metadata = static_cast<DownloadedWakeModel *>(
        heap_caps_calloc(1, sizeof(DownloadedWakeModel), MALLOC_CAP_8BIT));
#endif
    return DownloadedWakeModelPtr(metadata);
}

struct WakeDownloadRequest {
    char url[256];
    uint32_t generation;
    bool task_with_caps;
};

struct WakeSoundDownloadRequest {
    char url[192];
    bool task_with_caps;
};

struct BoundarySessionRequest {
    char wake_word[32];
    bool task_with_caps;
};

struct CaptureUploadRequest {
    uint8_t *pcm_data;
    size_t byte_count;
    int64_t queued_us;
    char upload_url[256];
    char source_device[64];
    char wake_word[32];
    char event_type[16];
    char detection_profile[32];
    char probability_history[128];
    float max_probability;
    float average_probability;
    float probability_cutoff;
    float peak_probability_cutoff;
    float rise_score;
    uint8_t active_window_count;
    uint8_t min_active_windows;
    bool task_with_caps;
};

struct PendingCloseMiss {
    bool active;
    int64_t due_us;
    char wake_word[32];
    char detection_profile[32];
    char probability_history[128];
    float max_probability;
    float average_probability;
    float probability_cutoff;
    float peak_probability_cutoff;
    float rise_score;
    uint8_t active_window_count;
    uint8_t min_active_windows;
};

struct SavedWakeModel {
    bool valid;
    char id[32];
    char label[48];
    char source[16];
    char url[256];
    uint8_t *custom_data;
    size_t custom_size;
};

uint8_t *s_wake_arena = nullptr;
bool s_wake_arena_psram = false;

const tflite::Model *s_wake_model = nullptr;
tflite::MicroInterpreter *s_wake_interpreter = nullptr;
tflite::MicroAllocator *s_wake_allocator = nullptr;
tflite::MicroResourceVariables *s_wake_resources = nullptr;
WakeOpResolver s_wake_resolver;
bool s_wake_resolver_ready = false;
alignas(tflite::MicroInterpreter) uint8_t s_wake_interpreter_storage[sizeof(tflite::MicroInterpreter)];
bool s_wake_interpreter_constructed = false;
FrontendConfig s_frontend_config;
FrontendState s_frontend_state;
bool s_frontend_ready = false;

uint8_t *s_boundary_arena = nullptr;
const tflite::Model *s_boundary_model = nullptr;
tflite::MicroInterpreter *s_boundary_interpreter = nullptr;
tflite::MicroAllocator *s_boundary_allocator = nullptr;
tflite::MicroResourceVariables *s_boundary_resources = nullptr;
alignas(tflite::MicroInterpreter) uint8_t s_boundary_interpreter_storage[sizeof(tflite::MicroInterpreter)];
bool s_boundary_interpreter_constructed = false;
FrontendConfig s_boundary_frontend_config;
FrontendState s_boundary_frontend_state;
bool s_boundary_frontend_ready = false;
bool s_boundary_ready = false;
bool s_boundary_arena_psram = false;
size_t s_boundary_arena_used = 0;
float s_boundary_threshold = kBoundaryDefaultThreshold;
int s_boundary_search_before_ms = kBoundaryDefaultSearchBeforeMs;
int s_boundary_search_after_ms = kBoundaryDefaultSearchAfterMs;
int s_boundary_endpoint_offset_ms = kBoundaryDefaultEndpointOffsetMs;
uint8_t *s_active_custom_boundary_data = nullptr;
size_t s_active_custom_boundary_size = 0;
uint64_t s_last_detection_sample = 0;
#if defined(TATER_ROOM_VERIFIER_ENFORCE)
constexpr int64_t kRoomVerifierTimeoutUs = 1500000;
int64_t s_room_verifier_deadline_us = 0;
uint64_t s_room_verifier_trigger_sample = 0;
uint32_t s_room_verifier_settings_generation = 0;
char s_room_verifier_wake_word[32] = "";
#endif
float s_last_boundary_score = 0.0f;
int32_t s_last_boundary_offset_ms = 0;
uint32_t s_boundary_estimates = 0;
uint32_t s_boundary_failures = 0;

int8_t s_feature_history[kWakeInputElements];
float s_score_window[kMaxSlidingWindow];
size_t s_feature_history_frames = 0;
size_t s_score_window_count = 0;
size_t s_score_window_index = 0;
int64_t s_cooldown_until_us = 0;
uint32_t s_feature_frames = 0;
uint32_t s_inference_count = 0;
uint32_t s_detection_count = 0;
size_t s_wake_arena_used = 0;
float s_last_score = 0.0f;
float s_last_average = 0.0f;
float s_last_peak = 0.0f;
float s_last_probability_threshold = 0.0f;
float s_last_peak_threshold = 0.0f;
float s_last_rise_score = 0.0f;
uint8_t s_last_active_window_count = 0;
uint8_t s_last_min_active_windows = 0;
uint16_t s_last_cooldown_ms = 0;
bool s_last_verification_required = false;
int32_t s_last_raw_score = 0;
char s_last_detection_profile[32] = "balanced";
char s_last_reject_reason[32] = "";
char s_last_error[96] = "not initialized";
bool s_ready = false;
bool s_runtime_was_enabled = false;
char s_active_wake_word[32] = "hey_tater";
char s_active_wake_label[48] = "Hey Tater";
char s_pending_wake_word[32] = "hey_tater";
char s_active_model_source[16] = "embedded";
char s_active_model_url[256] = "";
uint8_t *s_active_custom_model_data = nullptr;
size_t s_active_custom_model_size = 0;
volatile bool s_timer_stop_mode_requested = false;
bool s_timer_stop_mode_active = false;
SavedWakeModel s_timer_saved_model = {};
SemaphoreHandle_t s_custom_model_lock = nullptr;
SemaphoreHandle_t s_wake_sound_lock = nullptr;
DownloadedWakeModel s_pending_custom_model = {};
char s_requested_custom_url[256] = "";
char s_downloading_custom_url[256] = "";
bool s_custom_download_running = false;
bool s_custom_download_deferred_for_ota = false;
#if defined(TATER_ROOM_VERIFIER_ENABLED)
bool s_custom_cache_needs_verifier_refresh = false;
#endif
uint32_t s_custom_download_failures = 0;
uint32_t s_custom_cache_hits = 0;
uint32_t s_custom_cache_writes = 0;
uint32_t s_custom_cache_failures = 0;
uint32_t s_custom_download_generation = 0;
uint32_t s_observed_wake_settings_generation = 0;
int64_t s_custom_download_started_us = 0;
int64_t s_custom_download_retry_after_us = 0;
char s_requested_wake_sound_url[192] = "";
char s_downloading_wake_sound_url[192] = "";
bool s_wake_sound_download_running = false;
bool s_wake_sound_download_deferred_for_ota = false;
int64_t s_wake_sound_download_retry_after_us = 0;
uint32_t s_wake_sound_cache_hits = 0;
uint32_t s_wake_sound_cache_writes = 0;
uint32_t s_wake_sound_cache_failures = 0;
uint32_t s_wake_sound_download_failures = 0;
uint64_t s_audio_samples_seen = 0;
uint32_t s_audio_chunks_seen = 0;
uint32_t s_audio_nonzero_chunks = 0;
float s_audio_last_rms = 0.0f;
float s_audio_last_abs_mean = 0.0f;
int32_t s_audio_last_peak = 0;
int32_t s_audio_last_min = 0;
int32_t s_audio_last_max = 0;
int64_t s_audio_last_update_us = 0;
int64_t s_last_debug_log_us = 0;
int32_t s_feature_last_min = 0;
int32_t s_feature_last_max = 0;
float s_feature_last_mean = 0.0f;
int16_t *s_capture_ring = nullptr;
#if TATER_BOARD_ATOM_ECHO
tater_segmented_audio_t s_atom_capture_audio = {};
#endif
size_t s_capture_ring_start = 0;
size_t s_capture_ring_count = 0;
uint64_t s_capture_ring_end_sample = 0;
bool s_capture_ring_psram = false;
SemaphoreHandle_t s_capture_ring_lock = nullptr;
std::atomic<bool> s_boundary_session_running{false};
std::atomic<bool> s_boundary_reset_pending{false};
std::atomic<bool> s_capture_upload_running{false};
std::atomic<CaptureUploadRequest *> s_pending_capture_upload{nullptr};
std::atomic<uint32_t> s_capture_upload_count{0};
std::atomic<uint32_t> s_capture_upload_failures{0};
std::atomic<uint32_t> s_capture_upload_deferred{0};
std::atomic<uint32_t> s_capture_upload_skipped{0};
int64_t s_capture_idle_since_us = 0;
int64_t s_capture_retry_after_us = 0;
char s_capture_last_event_type[16] = "";
char s_capture_last_error[96] = "";
PendingCloseMiss s_pending_close_miss = {};
int64_t s_last_close_miss_upload_us = 0;
SemaphoreHandle_t s_wake_verifier_lock = nullptr;
uint32_t s_wake_verifier_generation = 0;
uint32_t s_wake_verifier_pending_id = 0;
uint32_t s_wake_verifier_last_id = 0;
uint32_t s_wake_verifier_completed_id = 0;
uint32_t s_wake_verifier_count = 0;
uint32_t s_wake_verifier_rejections = 0;
uint32_t s_wake_verifier_fail_open = 0;
bool s_wake_verifier_pending = false;
int64_t s_wake_verifier_deadline_us = 0;
char s_wake_verifier_pending_word[32] = "";
char s_wake_verifier_last_reason[64] = "";
#if TATER_BOARD_ATOM_ECHO
std::atomic<bool> s_atom_verification_needed{false}, s_atom_verification_done{true}, s_atom_verification_accepted{true};
std::atomic<uint32_t> s_atom_capture_pending_id{0};
int64_t s_atom_capture_deadline_us;
#else
std::atomic<uint32_t> s_native_capture_pending_id{0};
int64_t s_native_capture_deadline_us;
char s_native_capture_event[16] = "";
#endif

void set_last_error(const char *message)
{
    std::snprintf(s_last_error, sizeof(s_last_error), "%s", message ? message : "unknown");
}

void set_last_errorf(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    std::vsnprintf(s_last_error, sizeof(s_last_error), format, args);
    va_end(args);
}

void log_tensor(const char *label, const TfLiteTensor *tensor);
void poll_wake_verification_timeout(void);

bool ensure_wake_arena()
{
    if (s_wake_arena) {
        return true;
    }
#if TATER_BOARD_ATOM_ECHO
    static int64_t retry_after_us = 0;
    const int64_t now_us = esp_timer_get_time();
    if (now_us < retry_after_us) return false;
    retry_after_us = now_us + 1000000;
#endif

    s_wake_arena = static_cast<uint8_t *>(heap_caps_aligned_alloc(16, kWakeArenaSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    s_wake_arena_psram = s_wake_arena != nullptr;
    if (!s_wake_arena) {
        s_wake_arena = static_cast<uint8_t *>(heap_caps_aligned_alloc(16, kWakeArenaSize, MALLOC_CAP_8BIT));
    }
    if (!s_wake_arena) {
        set_last_errorf("wake arena alloc failed size=%u", (unsigned)kWakeArenaSize);
        ESP_LOGE(TAG, "wake arena alloc failed size=%u free=%u largest=%u", (unsigned)kWakeArenaSize,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        return false;
    }

#if TATER_BOARD_ATOM_ECHO
    retry_after_us = 0;
#endif
    std::memset(s_wake_arena, 0, kWakeArenaSize);
    return true;
}

bool check_status(TfLiteStatus status, const char *label)
{
    if (status == kTfLiteOk) {
        return true;
    }
    set_last_error(label);
    ESP_LOGE(TAG, "%s failed", label);
    return false;
}

bool register_wake_ops(WakeOpResolver &resolver)
{
    return check_status(resolver.AddCallOnce(), "wake AddCallOnce") &&
        check_status(resolver.AddVarHandle(), "wake AddVarHandle") &&
        check_status(resolver.AddReadVariable(), "wake AddReadVariable") &&
        check_status(resolver.AddAssignVariable(), "wake AddAssignVariable") &&
        check_status(resolver.AddReshape(), "wake AddReshape") &&
        check_status(resolver.AddConcatenation(), "wake AddConcatenation") &&
        check_status(resolver.AddStridedSlice(), "wake AddStridedSlice") &&
        check_status(resolver.AddConv2D(), "wake AddConv2D") &&
        check_status(resolver.AddDepthwiseConv2D(), "wake AddDepthwiseConv2D") &&
        check_status(resolver.AddSplitV(), "wake AddSplitV") &&
        check_status(resolver.AddFullyConnected(), "wake AddFullyConnected") &&
        check_status(resolver.AddLogistic(), "wake AddLogistic") &&
        check_status(resolver.AddQuantize(), "wake AddQuantize");
}

bool ensure_wake_ops()
{
    if (s_wake_resolver_ready) {
        return true;
    }
    s_wake_resolver_ready = register_wake_ops(s_wake_resolver);
    return s_wake_resolver_ready;
}

void reset_buffers()
{
    s_feature_history_frames = 0;
    s_score_window_count = 0;
    s_score_window_index = 0;
    s_last_score = 0.0f;
    s_last_average = 0.0f;
    s_last_peak = 0.0f;
    s_last_probability_threshold = 0.0f;
    s_last_peak_threshold = 0.0f;
    s_last_rise_score = 0.0f;
    s_last_active_window_count = 0;
    s_last_min_active_windows = 0;
    s_last_cooldown_ms = 0;
    s_last_verification_required = false;
    s_last_raw_score = 0;
    s_last_reject_reason[0] = '\0';
    std::memset(s_feature_history, 0, sizeof(s_feature_history));
    std::memset(s_score_window, 0, sizeof(s_score_window));
    if (s_frontend_ready) {
        FrontendReset(&s_frontend_state);
    }
}

void destroy_wake_interpreter()
{
    if (s_wake_interpreter_constructed && s_wake_interpreter) {
        s_wake_interpreter->~MicroInterpreter();
    }
    s_wake_interpreter = nullptr;
    s_wake_interpreter_constructed = false;
    s_wake_allocator = nullptr;
    s_wake_resources = nullptr;
    s_wake_arena_used = 0;
}

#if TATER_BOARD_ATOM_ECHO
void suspend_atom_wake_inference()
{
    if (!s_wake_arena) return;
    destroy_wake_interpreter();
    heap_caps_free(s_wake_arena);
    s_wake_arena = nullptr;
    s_ready = false;
    s_runtime_was_enabled = false;
    reset_buffers();
}
#endif

void destroy_boundary_interpreter()
{
    if (s_boundary_interpreter_constructed && s_boundary_interpreter) {
        s_boundary_interpreter->~MicroInterpreter();
    }
    s_boundary_interpreter = nullptr;
    s_boundary_interpreter_constructed = false;
    s_boundary_allocator = nullptr;
    s_boundary_resources = nullptr;
    s_boundary_arena_used = 0;
    s_boundary_ready = false;
}

bool ensure_boundary_arena()
{
#if TATER_BOARD_ATOM_ECHO
    // Wake inference is paused throughout a boundary session. Only one
    // interpreter may own this arena; destroy it before changing models.
    s_boundary_arena = s_wake_arena;
    s_boundary_arena_psram = false;
    return s_boundary_arena != nullptr;
#else
    if (s_boundary_arena) {
        return true;
    }
    s_boundary_arena = static_cast<uint8_t *>(
        heap_caps_malloc(kBoundaryArenaSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
    );
    s_boundary_arena_psram = s_boundary_arena != nullptr;
    if (!s_boundary_arena) {
        ESP_LOGW(TAG, "wake boundary arena unavailable bytes=%u", (unsigned)kBoundaryArenaSize);
        return false;
    }
    return true;
#endif
}

bool configure_boundary_model_bytes(
    const uint8_t *data,
    size_t model_size,
    float threshold,
    int search_before_ms,
    int search_after_ms,
    int endpoint_offset_ms
)
{
    if (!data || model_size == 0 || !ensure_wake_ops() || !ensure_boundary_arena()) {
        return false;
    }
    const tflite::Model *model = tflite::GetModel(data);
    if (!model || model->version() != TFLITE_SCHEMA_VERSION) {
        ESP_LOGW(TAG, "wake boundary schema mismatch bytes=%u", (unsigned)model_size);
        return false;
    }

    destroy_boundary_interpreter();
    std::memset(s_boundary_arena, 0, kBoundaryArenaSize);
    s_boundary_model = model;
    s_boundary_allocator = tflite::MicroAllocator::Create(s_boundary_arena, kBoundaryArenaSize);
    if (!s_boundary_allocator) {
        return false;
    }
    s_boundary_resources = tflite::MicroResourceVariables::Create(
        s_boundary_allocator,
        kWakeResourceVariableCount
    );
    if (!s_boundary_resources) {
        destroy_boundary_interpreter();
        return false;
    }
    s_boundary_interpreter = new (s_boundary_interpreter_storage) tflite::MicroInterpreter(
        s_boundary_model,
        s_wake_resolver,
        s_boundary_allocator,
        s_boundary_resources
    );
    s_boundary_interpreter_constructed = true;
    if (s_boundary_interpreter->AllocateTensors() != kTfLiteOk) {
        ESP_LOGW(TAG, "wake boundary AllocateTensors failed arena=%u model=%u", (unsigned)kBoundaryArenaSize, (unsigned)model_size);
        destroy_boundary_interpreter();
        return false;
    }
    TfLiteTensor *input = s_boundary_interpreter->input(0);
    TfLiteTensor *output = s_boundary_interpreter->output(0);
    if (!input || !output || input->type != kTfLiteInt8 || output->type != kTfLiteUInt8
            || input->bytes < kWakeInputElements || output->bytes < 1) {
        ESP_LOGW(TAG, "wake boundary tensor contract mismatch");
        destroy_boundary_interpreter();
        return false;
    }
    s_boundary_threshold = threshold > 0.0f && threshold <= 1.0f
        ? threshold
        : kBoundaryDefaultThreshold;
    s_boundary_search_before_ms = search_before_ms > 0 ? search_before_ms : kBoundaryDefaultSearchBeforeMs;
    s_boundary_search_after_ms = search_after_ms >= 0 ? search_after_ms : kBoundaryDefaultSearchAfterMs;
    s_boundary_endpoint_offset_ms = endpoint_offset_ms;
    s_boundary_arena_used = s_boundary_interpreter->arena_used_bytes();
    s_boundary_ready = true;
    ESP_LOGI(
        TAG,
        "wake boundary ready model=%u arena=%u used=%u threshold=%.3f search=-%d/+%d offset=%d psram=%d",
        (unsigned)model_size,
        (unsigned)kBoundaryArenaSize,
        (unsigned)s_boundary_arena_used,
        (double)s_boundary_threshold,
        s_boundary_search_before_ms,
        s_boundary_search_after_ms,
        s_boundary_endpoint_offset_ms,
        s_boundary_arena_psram
    );
    return true;
}

bool configure_embedded_boundary()
{
    const tater_wake_model_asset_t *asset = tater_wake_boundary_asset();
    if (!asset || !asset->data || !asset->end || asset->end <= asset->data) {
        return false;
    }
    return configure_boundary_model_bytes(
        asset->data,
        static_cast<size_t>(asset->end - asset->data),
#if defined(TATER_ROOM_VERIFIER_ENABLED)
        kTrainedBoundaryThreshold,
#else
        kBoundaryDefaultThreshold,
#endif
        kBoundaryDefaultSearchBeforeMs,
        kBoundaryDefaultSearchAfterMs,
        kBoundaryDefaultEndpointOffsetMs
    );
}

bool configure_wake_model_bytes(
    const char *id,
    const char *label,
    const uint8_t *data,
    size_t model_size,
    const char *source_url,
    bool preserve_previous_custom = false
)
{
    if (!data || model_size == 0) {
        set_last_error("wake model asset missing");
        ESP_LOGE(TAG, "wake model asset missing");
        return false;
    }

    const tflite::Model *model = tflite::GetModel(data);
    if (!model || model->version() != TFLITE_SCHEMA_VERSION) {
        set_last_errorf("wake schema mismatch model=%u", (unsigned)model_size);
        ESP_LOGE(TAG, "wake model schema mismatch id=%s size=%u", id ? id : "", (unsigned)model_size);
        return false;
    }
    if (!ensure_wake_ops() || !ensure_wake_arena()) {
        return false;
    }

    uint8_t *old_custom_model_data = s_active_custom_model_data;

    s_ready = false;
    destroy_wake_interpreter();
    std::memset(s_wake_arena, 0, kWakeArenaSize);
    s_wake_model = model;
    s_wake_allocator = tflite::MicroAllocator::Create(s_wake_arena, kWakeArenaSize);
    if (!s_wake_allocator) {
        set_last_error("wake allocator Create failed");
        ESP_LOGE(TAG, "wake allocator Create failed");
        return false;
    }
    s_wake_resources = tflite::MicroResourceVariables::Create(s_wake_allocator, kWakeResourceVariableCount);
    if (!s_wake_resources) {
        set_last_error("wake resource variables Create failed");
        ESP_LOGE(TAG, "wake resource variables Create failed");
        return false;
    }
    s_wake_interpreter = new (s_wake_interpreter_storage) tflite::MicroInterpreter(
        s_wake_model,
        s_wake_resolver,
        s_wake_allocator,
        s_wake_resources
    );
    s_wake_interpreter_constructed = true;
    if (s_wake_interpreter->AllocateTensors() != kTfLiteOk) {
        set_last_errorf("wake AllocateTensors failed arena=%u model=%u", (unsigned)kWakeArenaSize, (unsigned)model_size);
        ESP_LOGE(TAG, "wake AllocateTensors failed id=%s arena=%u model=%u", id ? id : "", (unsigned)kWakeArenaSize, (unsigned)model_size);
        destroy_wake_interpreter();
        return false;
    }

    s_wake_arena_used = s_wake_interpreter->arena_used_bytes();
    std::snprintf(s_active_wake_word, sizeof(s_active_wake_word), "%s", id && id[0] ? id : "custom_url");
    std::snprintf(s_active_wake_label, sizeof(s_active_wake_label), "%s", label && label[0] ? label : s_active_wake_word);
    if (source_url && source_url[0]) {
        std::snprintf(s_active_model_source, sizeof(s_active_model_source), "%s", "url");
        std::snprintf(s_active_model_url, sizeof(s_active_model_url), "%s", source_url);
        s_active_custom_model_data = const_cast<uint8_t *>(data);
        s_active_custom_model_size = model_size;
        if (old_custom_model_data && old_custom_model_data != data && !preserve_previous_custom) {
            free_custom_model_bytes(old_custom_model_data);
        }
    } else {
        std::snprintf(s_active_model_source, sizeof(s_active_model_source), "%s", "embedded");
        s_active_model_url[0] = '\0';
        s_active_custom_model_data = nullptr;
        s_active_custom_model_size = 0;
        if (old_custom_model_data && !preserve_previous_custom) {
            free_custom_model_bytes(old_custom_model_data);
        }
    }
    log_tensor("wake input", s_wake_interpreter->input(0));
    log_tensor("wake output", s_wake_interpreter->output(0));

    reset_buffers();
    s_ready = true;
    set_last_error("ready");
    ESP_LOGI(
        TAG,
        "microWakeWord model active id=%s label=%s source=%s model=%u wake_arena=%u wake_used=%u wake_psram=%d",
        s_active_wake_word,
        s_active_wake_label,
        s_active_model_source,
        (unsigned)model_size,
        (unsigned)kWakeArenaSize,
        (unsigned)s_wake_arena_used,
        s_wake_arena_psram
    );
    return true;
}

bool configure_wake_model(const tater_wake_model_asset_t *asset)
{
    if (!asset || !asset->data || !asset->end || asset->end <= asset->data) {
        set_last_error("wake model asset missing");
        ESP_LOGE(TAG, "wake model asset missing");
        return false;
    }
    bool configured = configure_wake_model_bytes(
        asset->id,
        asset->label,
        asset->data,
        static_cast<size_t>(asset->end - asset->data),
        nullptr
    );
#if defined(TATER_ROOM_VERIFIER_ENABLED)
    if (configured) tater_room_verifier::select_builtin(std::strcmp(asset->id, "hey_tater") == 0);
#endif
    if (configured && std::strcmp(asset->id, "hey_tater") == 0) {
        uint8_t *old_boundary = s_active_custom_boundary_data;
        s_active_custom_boundary_data = nullptr;
        s_active_custom_boundary_size = 0;
#if !TATER_BOARD_ATOM_ECHO
        (void)configure_embedded_boundary();
#else
        destroy_wake_interpreter();
        s_ready = false;
        s_atom_boundary_validated = configure_embedded_boundary();
        s_atom_boundary_arena_used = s_boundary_arena_used;
        destroy_boundary_interpreter();
        s_boundary_arena = nullptr;
        configured = configure_wake_model_bytes(asset->id, asset->label, asset->data,
            static_cast<size_t>(asset->end - asset->data), nullptr);
#endif
        if (old_boundary) {
            free_custom_model_bytes(old_boundary);
        }
    }
    return configured;
}

bool configure_downloaded_wake_model(DownloadedWakeModel *model)
{
    if (!model || !model->data || model->size == 0) {
        return false;
    }
#if TATER_BOARD_ATOM_ECHO
    uint8_t *wake_data = model->data;
    size_t wake_size = model->size;
    if (!configure_wake_model_bytes(model->id, model->label, wake_data, wake_size, model->source_url)) return false;
    model->data = nullptr;
    s_active_custom_boundary_data = nullptr;
    s_active_custom_boundary_size = 0;
    s_atom_boundary_validated = false;
    destroy_wake_interpreter();
    s_ready = false;
    destroy_boundary_interpreter();
    if (model->has_boundary && model->boundary_data) {
        s_atom_boundary_validated = configure_boundary_model_bytes(model->boundary_data, model->boundary_size,
            model->boundary_threshold, model->boundary_search_before_ms,
            model->boundary_search_after_ms, model->boundary_endpoint_offset_ms);
        if (s_atom_boundary_validated) {
            s_active_custom_boundary_data = model->boundary_data;
            s_active_custom_boundary_size = model->boundary_size;
            s_atom_boundary_arena_used = s_boundary_arena_used;
        }
    }
    model->boundary_data = nullptr;
    destroy_boundary_interpreter();
    s_boundary_arena = nullptr;
    return configure_wake_model_bytes(model->id, model->label, wake_data, wake_size, model->source_url);
#else
    if (!configure_wake_model_bytes(
            model->id,
            model->label,
            model->data,
            model->size,
            model->source_url)) {
        return false;
    }
    model->data = nullptr;
    model->size = 0;
#if defined(TATER_ROOM_VERIFIER_ENABLED)
    tater_room_verifier::select_profile(model->verifier_profile, model->id);
    model->verifier_profile = nullptr;
    s_custom_cache_needs_verifier_refresh = model->refresh_verifier;
#endif

    uint8_t *old_boundary = s_active_custom_boundary_data;
    s_active_custom_boundary_data = nullptr;
    s_active_custom_boundary_size = 0;
    destroy_boundary_interpreter();
    bool boundary_ok = false;
    if (model->has_boundary && model->boundary_data && model->boundary_size > 0) {
        boundary_ok = configure_boundary_model_bytes(
            model->boundary_data,
            model->boundary_size,
            model->boundary_threshold,
            model->boundary_search_before_ms,
            model->boundary_search_after_ms,
            model->boundary_endpoint_offset_ms
        );
        if (boundary_ok) {
            s_active_custom_boundary_data = model->boundary_data;
            s_active_custom_boundary_size = model->boundary_size;
            model->boundary_data = nullptr;
            model->boundary_size = 0;
        }
    }
    if (old_boundary) {
        free_custom_model_bytes(old_boundary);
    }
    if (model->boundary_data) {
        free_custom_model_bytes(model->boundary_data);
        model->boundary_data = nullptr;
        model->boundary_size = 0;
    }
    if (model->has_boundary && !boundary_ok) {
        ESP_LOGW(TAG, "custom wake model active without requested boundary model");
    }
    ESP_LOGI(
        TAG,
        "wake model activation complete task=%s stack_min_free=%u",
        pcTaskGetName(nullptr),
        (unsigned)uxTaskGetStackHighWaterMark(nullptr)
    );
    return true;
#endif
}

#if TATER_BOARD_ATOM_ECHO
void restore_atom_active_wake()
{
    if (s_active_custom_model_data && std::strcmp(s_active_model_source, "url") == 0) {
        char id[sizeof(s_active_wake_word)], label[sizeof(s_active_wake_label)], url[sizeof(s_active_model_url)];
        std::memcpy(id, s_active_wake_word, sizeof(id));
        std::memcpy(label, s_active_wake_label, sizeof(label));
        std::memcpy(url, s_active_model_url, sizeof(url));
        (void)configure_wake_model_bytes(id, label, s_active_custom_model_data, s_active_custom_model_size, url);
    } else {
        (void)configure_wake_model(tater_wake_model_asset_lookup("hey_tater"));
    }
}
#endif

bool restore_saved_wake_model()
{
    if (!s_timer_saved_model.valid) {
        s_timer_stop_mode_active = false;
        return true;
    }

    bool restored = false;
    if (std::strcmp(s_timer_saved_model.source, "url") == 0
            && s_timer_saved_model.custom_data
            && s_timer_saved_model.custom_size > 0) {
        restored = configure_wake_model_bytes(
            s_timer_saved_model.id,
            s_timer_saved_model.label,
            s_timer_saved_model.custom_data,
            s_timer_saved_model.custom_size,
            s_timer_saved_model.url
        );
    } else {
        const tater_wake_model_asset_t *asset = tater_wake_model_asset_lookup(s_timer_saved_model.id);
        restored = configure_wake_model(asset);
    }

    if (!restored) {
        ESP_LOGE(TAG, "failed to restore wake model after timer stop mode id=%s", s_timer_saved_model.id);
        return false;
    }
    s_timer_saved_model = {};
    s_timer_stop_mode_active = false;
    ESP_LOGI(TAG, "restored normal wake model after timer alarm");
    return true;
}

bool enter_timer_stop_mode()
{
    if (s_timer_stop_mode_active) {
        return true;
    }
    const tater_wake_model_asset_t *stop_model = tater_wake_model_asset_lookup("stop");
    if (!stop_model || !stop_model->data || !stop_model->end || stop_model->end <= stop_model->data) {
        set_last_error("timer stop wake model missing");
        ESP_LOGE(TAG, "timer stop wake model missing");
        return false;
    }

    SavedWakeModel saved = {};
    saved.valid = s_ready;
    std::snprintf(saved.id, sizeof(saved.id), "%s", s_active_wake_word);
    std::snprintf(saved.label, sizeof(saved.label), "%s", s_active_wake_label);
    std::snprintf(saved.source, sizeof(saved.source), "%s", s_active_model_source);
    std::snprintf(saved.url, sizeof(saved.url), "%s", s_active_model_url);
    saved.custom_data = s_active_custom_model_data;
    saved.custom_size = s_active_custom_model_size;
    s_timer_saved_model = saved;

    bool configured = configure_wake_model_bytes(
        stop_model->id,
        stop_model->label,
        stop_model->data,
        static_cast<size_t>(stop_model->end - stop_model->data),
        nullptr,
        true
    );
    if (!configured) {
        ESP_LOGE(TAG, "failed to activate timer stop wake model");
        (void)restore_saved_wake_model();
        return false;
    }
    s_timer_stop_mode_active = true;
    ESP_LOGI(TAG, "timer stop wake model active");
    return true;
}

bool is_custom_wake_word(const char *wake_word)
{
    return wake_word && (
        std::strcmp(wake_word, "custom_url") == 0 ||
        std::strcmp(wake_word, "custom") == 0 ||
        std::strcmp(wake_word, "url") == 0
    );
}

const char *active_detection_wake_word(const tater_live_settings_t *settings)
{
    // Capture and voice metadata must identify the model that produced the
    // detection. For URL-backed models, settings->wake_word is only the
    // "custom_url" selector while s_active_wake_word comes from the model JSON.
    if (s_active_wake_word[0]) {
        return s_active_wake_word;
    }
    if (settings && settings->wake_word[0]) {
        return settings->wake_word;
    }
    return "hey_tater";
}

bool is_absolute_url(const char *url)
{
    return url && (
        std::strncmp(url, "http://", 7) == 0 ||
        std::strncmp(url, "https://", 8) == 0
    );
}

bool ends_with(const char *value, const char *suffix)
{
    if (!value || !suffix) {
        return false;
    }
    size_t value_len = std::strlen(value);
    size_t suffix_len = std::strlen(suffix);
    return value_len >= suffix_len && std::strcmp(value + value_len - suffix_len, suffix) == 0;
}

uint8_t *download_alloc(size_t size)
{
    uint8_t *data = static_cast<uint8_t *>(heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!data && tater_download_internal_fallback_allowed(size)) {
        data = static_cast<uint8_t *>(heap_caps_malloc(size, MALLOC_CAP_8BIT));
    }
    return data;
}

bool http_download_to_memory(
    const char *url,
    size_t max_bytes,
    bool null_terminate,
    uint8_t **out_data,
    size_t *out_size,
    bool *deferred_for_ota
)
{
    if (out_data) {
        *out_data = nullptr;
    }
    if (out_size) {
        *out_size = 0;
    }
    if (deferred_for_ota) {
        *deferred_for_ota = false;
    }
    if (!url || !url[0] || !out_data || !out_size || max_bytes == 0) {
        return false;
    }
    if (!tater_background_download_allowed(tater_ota_is_running())) {
        if (deferred_for_ota) {
            *deferred_for_ota = true;
        }
        set_last_error("background download deferred during OTA");
        return false;
    }

    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.timeout_ms = 20000;
    cfg.buffer_size = 4096;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.user_agent = "Tater-Native-Satellite/0.1";
    cfg.max_redirection_count = 4;
    cfg.disable_auto_redirect = false;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        set_last_error("wake download client init failed");
        return false;
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wake download open failed url=%s err=%s", url, esp_err_to_name(err));
        esp_http_client_cleanup(client);
        set_last_errorf("wake download open failed: %s", esp_err_to_name(err));
        return false;
    }

    int64_t content_len = esp_http_client_fetch_headers(client);
    size_t capacity = tater_download_allocation_size(content_len, max_bytes, null_terminate);
    if (capacity == 0) {
        ESP_LOGE(TAG, "wake download too large url=%s bytes=%lld max=%u", url, (long long)content_len, (unsigned)max_bytes);
        esp_http_client_cleanup(client);
        set_last_error("wake download too large");
        return false;
    }

    uint8_t *buffer = download_alloc(capacity);
    if (!buffer) {
        set_last_errorf("wake download alloc failed size=%u", (unsigned)capacity);
        ESP_LOGE(
            TAG,
            "wake download alloc failed url=%s size=%u psram=%u internal=%u largest_internal=%u",
            url,
            (unsigned)capacity,
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)
        );
        esp_http_client_cleanup(client);
        return false;
    }

    const bool known_length = content_len > 0;
    const size_t payload_capacity = known_length ? (size_t)content_len : max_bytes;

    size_t used = 0;
    while (used < payload_capacity) {
        if (!tater_background_download_allowed(tater_ota_is_running())) {
            if (deferred_for_ota) {
                *deferred_for_ota = true;
            }
            set_last_error("background download deferred during OTA");
            esp_http_client_cleanup(client);
            heap_caps_free(buffer);
            return false;
        }
        int got = esp_http_client_read(
            client,
            reinterpret_cast<char *>(buffer + used),
            payload_capacity - used
        );
        if (got < 0) {
            ESP_LOGE(TAG, "wake download read failed url=%s", url);
            esp_http_client_cleanup(client);
            heap_caps_free(buffer);
            set_last_error("wake download read failed");
            return false;
        }
        if (got == 0) {
            break;
        }
        used += static_cast<size_t>(got);
    }

    esp_http_client_cleanup(client);
    if (used == 0) {
        heap_caps_free(buffer);
        set_last_error("wake download empty");
        ESP_LOGE(TAG, "wake download empty url=%s", url);
        return false;
    }
    if (known_length && used != (size_t)content_len) {
        heap_caps_free(buffer);
        set_last_error("wake download truncated");
        ESP_LOGE(
            TAG,
            "wake download truncated url=%s bytes=%u expected=%lld",
            url,
            (unsigned)used,
            (long long)content_len
        );
        return false;
    }
    if (!known_length && used >= max_bytes) {
        heap_caps_free(buffer);
        set_last_error("wake download exceeded limit");
        ESP_LOGE(TAG, "wake download exceeded limit url=%s max=%u", url, (unsigned)max_bytes);
        return false;
    }
    if (null_terminate) {
        buffer[used] = 0;
    }
    *out_data = buffer;
    *out_size = used;
    ESP_LOGI(TAG, "wake download complete url=%s bytes=%u", url, (unsigned)used);
    return true;
}

bool read_cache_file(const char *path, size_t max_bytes, bool null_terminate, uint8_t **out_data, size_t *out_size)
{
    if (out_data) {
        *out_data = nullptr;
    }
    if (out_size) {
        *out_size = 0;
    }
    if (!tater_cache_ready() || !path || !out_data || !out_size || max_bytes == 0) {
        return false;
    }

    FILE *file = std::fopen(path, "rb");
    if (!file) {
        return false;
    }
    if (std::fseek(file, 0, SEEK_END) != 0) {
        std::fclose(file);
        return false;
    }
    long file_size = std::ftell(file);
    if (file_size <= 0 || static_cast<size_t>(file_size) > max_bytes) {
        std::fclose(file);
        return false;
    }
    if (std::fseek(file, 0, SEEK_SET) != 0) {
        std::fclose(file);
        return false;
    }

    size_t alloc_size = static_cast<size_t>(file_size) + (null_terminate ? 1 : 0);
    uint8_t *data = download_alloc(alloc_size);
    if (!data) {
        std::fclose(file);
        return false;
    }
    size_t got = std::fread(data, 1, static_cast<size_t>(file_size), file);
    std::fclose(file);
    if (got != static_cast<size_t>(file_size)) {
        heap_caps_free(data);
        return false;
    }
    if (null_terminate) {
        data[got] = 0;
    }
    *out_data = data;
    *out_size = got;
    return true;
}

bool write_cache_file_atomic(const char *path, const uint8_t *data, size_t size)
{
    if (!tater_cache_ready() || !path || !data || size == 0) {
        return false;
    }

    char tmp_path[96];
    std::snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    std::remove(tmp_path);
    FILE *file = std::fopen(tmp_path, "wb");
    if (!file) {
        ESP_LOGW(TAG, "cache open failed path=%s", tmp_path);
        return false;
    }
    // SPIFFS can reclaim only a bounded number of pages per write. A whole
    // model can exceed that budget after replacing an older cached model.
    // Small writes let it reclaim deleted pages without formatting the cache.
    size_t written = 0;
    while (written < size) {
        size_t chunk = std::min(size - written, static_cast<size_t>(4096));
        size_t count = std::fwrite(data + written, 1, chunk, file);
        written += count;
        if (count != chunk) break;
    }
    bool close_ok = std::fclose(file) == 0;
    if (written != size || !close_ok) {
        std::remove(tmp_path);
        ESP_LOGW(TAG, "cache write failed path=%s written=%u size=%u", tmp_path, (unsigned)written, (unsigned)size);
        return false;
    }
    std::remove(path);
    if (std::rename(tmp_path, path) != 0) {
        std::remove(tmp_path);
        ESP_LOGW(TAG, "cache rename failed path=%s", path);
        return false;
    }
    return true;
}

bool write_cache_json_atomic(const char *path, cJSON *root)
{
    if (!root) {
        return false;
    }
    char *json = cJSON_PrintUnformatted(root);
    if (!json) {
        return false;
    }
    bool ok = write_cache_file_atomic(path, reinterpret_cast<const uint8_t *>(json), std::strlen(json));
    cJSON_free(json);
    return ok;
}

void id_from_url(const char *url, char *out, size_t out_len)
{
    if (!out || out_len == 0) {
        return;
    }
    out[0] = '\0';
    if (!url || !url[0]) {
        std::snprintf(out, out_len, "%s", "custom_url");
        return;
    }
    const char *start = std::strrchr(url, '/');
    start = start ? start + 1 : url;
    size_t written = 0;
    for (const char *p = start; *p && *p != '?' && *p != '#' && written + 1 < out_len; ++p) {
        if (*p == '.') {
            break;
        }
        char c = *p == ' ' || *p == '-' ? '_' : *p;
        out[written++] = c;
    }
    out[written] = '\0';
    if (out[0] == '\0') {
        std::snprintf(out, out_len, "%s", "custom_url");
    }
}

void set_capture_last_error(const char *message)
{
    std::snprintf(s_capture_last_error, sizeof(s_capture_last_error), "%s", message ? message : "");
}

uint8_t score_to_raw(float score)
{
    if (score <= 0.0f) {
        return 0;
    }
    if (score >= 1.0f) {
        return 255;
    }
    return static_cast<uint8_t>((score * 255.0f) + 0.5f);
}

size_t normalized_score_window(const tater_live_settings_t *settings)
{
    size_t window = settings ? settings->wake_sliding_window : 5;
#if defined(TATER_ROOM_VERIFIER_ENABLED)
    uint8_t verifier_window = 0;
    float threshold = 0.0f;
    if (tater_room_verifier::detector_policy(&threshold, &verifier_window)) window = verifier_window;
#endif
    if (window < 1) {
        return 1;
    }
    if (window > kMaxSlidingWindow) {
        return kMaxSlidingWindow;
    }
    return window;
}

size_t score_window_count(size_t window)
{
    return std::min(s_score_window_count, window);
}

size_t score_window_oldest_index(size_t count, size_t window)
{
    return count >= window ? s_score_window_index : 0;
}

float score_window_value_at(size_t offset, size_t count, size_t window)
{
    if (count == 0 || window == 0) {
        return 0.0f;
    }
    size_t oldest = score_window_oldest_index(count, window);
    return s_score_window[(oldest + offset) % window];
}

float score_window_rise_score(size_t count, size_t window)
{
    if (count < window || window < 2) {
        return 0.0f;
    }
    size_t edge_count = window / 2;
    if (edge_count == 0) {
        return 0.0f;
    }

    float early_sum = 0.0f;
    float late_sum = 0.0f;
    for (size_t i = 0; i < edge_count; i++) {
        early_sum += score_window_value_at(i, count, window);
        late_sum += score_window_value_at(window - edge_count + i, count, window);
    }
    return (late_sum / static_cast<float>(edge_count)) - (early_sum / static_cast<float>(edge_count));
}

void format_probability_history(char *out, size_t out_len)
{
    if (!out || out_len == 0) {
        return;
    }
    out[0] = '\0';
    size_t used = 0;
    size_t window = tater_live_settings_get() ? tater_live_settings_get()->wake_sliding_window : 5;
    if (window < 1) {
        window = 1;
    } else if (window > kMaxSlidingWindow) {
        window = kMaxSlidingWindow;
    }
    size_t count = s_score_window_count > window ? window : s_score_window_count;
    size_t oldest = count >= window ? s_score_window_index : 0;
    for (size_t i = 0; i < count && used + 1 < out_len; i++) {
        size_t index = (oldest + i) % window;
        int written = std::snprintf(
            out + used,
            out_len - used,
            "%s%u",
            used == 0 ? "" : ",",
            (unsigned)score_to_raw(s_score_window[index])
        );
        if (written <= 0) {
            break;
        }
        if ((size_t)written >= out_len - used) {
            out[out_len - 1] = '\0';
            break;
        }
        used += (size_t)written;
    }
}

uint8_t active_windows_at_or_above(float cutoff, size_t window)
{
    uint8_t active = 0;
    size_t count = score_window_count(window);
    for (size_t i = 0; i < count; i++) {
        if (score_window_value_at(i, count, window) >= cutoff) {
            active++;
        }
    }
    return active;
}

int16_t &capture_ring_sample(size_t index)
{
#if TATER_BOARD_ATOM_ECHO
    return *tater_segmented_audio_sample(&s_atom_capture_audio, index);
#else
    return s_capture_ring[index];
#endif
}

#if TATER_BOARD_ATOM_ECHO
void free_atom_capture_audio()
{
    for (auto &block : s_atom_capture_audio.blocks) {
        heap_caps_free(block);
        block = nullptr;
    }
    s_atom_capture_audio.start = 0;
    s_capture_ring = nullptr;
    s_capture_ring_count = s_capture_ring_start = 0;
}
#endif

bool ensure_capture_ring()
{
#if TATER_BOARD_ATOM_ECHO
    if (s_capture_ring_lock) xSemaphoreTake(s_capture_ring_lock, portMAX_DELAY);
    struct CaptureAllocationScope {
        ~CaptureAllocationScope() { if (s_capture_ring_lock) xSemaphoreGive(s_capture_ring_lock); }
    } allocation_scope;
    if (!s_wake_arena || s_atom_capture_suspended.load()
            || (s_atom_playback_hold.load() && !s_atom_memory_restoring)) return false;
#endif
    if (s_capture_ring) {
        return true;
    }
#if TATER_BOARD_ATOM_ECHO
    static int64_t retry_after_us = 0;
    const int64_t now_us = esp_timer_get_time();
    if (now_us < retry_after_us) return false;
    retry_after_us = now_us + 1000000;
#else
    s_capture_ring = static_cast<int16_t *>(
        heap_caps_malloc(kCaptureBufferSamples * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
    );
    s_capture_ring_psram = s_capture_ring != nullptr;
    if (!s_capture_ring) {
        s_capture_ring = static_cast<int16_t *>(heap_caps_malloc(kCaptureBufferSamples * sizeof(int16_t), MALLOC_CAP_8BIT));
    }
#endif
#if TATER_BOARD_ATOM_ECHO
    static_assert(kCaptureBufferSamples == TATER_AUDIO_SEGMENT_CAPACITY);
    for (auto &block : s_atom_capture_audio.blocks) {
        block = static_cast<int16_t *>(heap_caps_calloc(TATER_AUDIO_SEGMENT_SAMPLES, sizeof(int16_t), MALLOC_CAP_8BIT));
        if (!block) {
            ESP_LOGW(TAG, "Atom audio history allocation failed block=%u free=%u largest=%u",
                (unsigned)(&block - s_atom_capture_audio.blocks),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
            free_atom_capture_audio();
            break;
        }
    }
    s_capture_ring = s_atom_capture_audio.blocks[0];
#endif
    if (!s_capture_ring) {
        set_capture_last_error("capture ring alloc failed");
        ESP_LOGW(TAG, "trainer capture ring alloc failed samples=%u", (unsigned)kCaptureBufferSamples);
        return false;
    }
#if TATER_BOARD_ATOM_ECHO
    retry_after_us = 0;
#endif
    s_capture_ring_start = 0;
    s_capture_ring_count = 0;
    s_capture_ring_end_sample = s_audio_samples_seen;
#if !TATER_BOARD_ATOM_ECHO
    std::memset(s_capture_ring, 0, kCaptureBufferSamples * sizeof(int16_t));
#endif
    ESP_LOGI(TAG, "trainer capture ring ready samples=%u psram=%d", (unsigned)kCaptureBufferSamples, s_capture_ring_psram);
    return true;
}

bool capture_settings_enabled(const tater_live_settings_t *settings)
{
    if (!settings) {
        return false;
    }
    tater_wake_detection_policy_t policy = tater_wake_detection_policy_make(
        settings->wake_sensitivity,
        settings->wake_environment,
        settings->wake_threshold,
        settings->wake_sliding_window
    );
    return settings->capture_wake_audio
        || settings->capture_close_misses
        || std::strcmp(settings->wake_verifier_mode, "off") != 0
        || policy.require_verification;
}

void append_capture_audio(const int16_t *pcm, size_t sample_count)
{
    const tater_live_settings_t *settings = tater_live_settings_get();
    bool boundary_capture = s_boundary_ready;
#if defined(TATER_ROOM_VERIFIER_ENABLED)
    constexpr bool room_verifier_capture = true;
#else
    constexpr bool room_verifier_capture = false;
#endif
#if TATER_BOARD_ATOM_ECHO
    if (s_atom_playback_hold.load()
            || (!s_setup_diagnostics && !tater_protocol_can_start_local_wake())) return;
    if (s_atom_capture_suspended) {
        if (s_boundary_session_running.load(std::memory_order_acquire) || tater_protocol_voice_active()) return;
        s_atom_capture_suspended = false;
    }
    if (tater_protocol_voice_active()) return;
    boundary_capture = s_atom_boundary_validated;
#endif
    if ((!boundary_capture && !room_verifier_capture && !capture_settings_enabled(settings))
        || !pcm || sample_count == 0 || !ensure_capture_ring()) {
        return;
    }
    if (s_capture_ring_lock) {
        xSemaphoreTake(s_capture_ring_lock, portMAX_DELAY);
    }
#if TATER_BOARD_ATOM_ECHO
    if (!s_capture_ring || s_atom_capture_suspended.load()) {
        if (s_capture_ring_lock) xSemaphoreGive(s_capture_ring_lock);
        return;
    }
#endif
    for (size_t i = 0; i < sample_count; i++) {
        if (s_capture_ring_count < kCaptureBufferSamples) {
            size_t index = (s_capture_ring_start + s_capture_ring_count) % kCaptureBufferSamples;
            capture_ring_sample(index) = pcm[i];
            s_capture_ring_count++;
        } else {
            capture_ring_sample(s_capture_ring_start) = pcm[i];
            s_capture_ring_start = (s_capture_ring_start + 1) % kCaptureBufferSamples;
        }
    }
    s_capture_ring_end_sample += sample_count;
    if (s_capture_ring_lock) {
        xSemaphoreGive(s_capture_ring_lock);
    }
}

uint8_t *snapshot_capture_audio(size_t *out_byte_count)
{
    if (out_byte_count) {
        *out_byte_count = 0;
    }
    if (!out_byte_count || !s_capture_ring) {
        return nullptr;
    }
    if (s_capture_ring_lock) {
        xSemaphoreTake(s_capture_ring_lock, portMAX_DELAY);
    }
    if (!s_capture_ring || s_capture_ring_count < (size_t)(kAudioSampleRate / 2)) {
        if (s_capture_ring_lock) {
            xSemaphoreGive(s_capture_ring_lock);
        }
        return nullptr;
    }
    size_t sample_count = s_capture_ring_count;
    size_t byte_count = sample_count * sizeof(int16_t);
    uint8_t *raw = static_cast<uint8_t *>(heap_caps_malloc(byte_count, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!raw) {
        if (s_capture_ring_lock) {
            xSemaphoreGive(s_capture_ring_lock);
        }
        set_capture_last_error("capture snapshot alloc failed");
        ESP_LOGW(TAG, "trainer capture snapshot alloc failed bytes=%u", (unsigned)byte_count);
        return nullptr;
    }
    int16_t *dst = reinterpret_cast<int16_t *>(raw);
    for (size_t i = 0; i < sample_count; i++) {
        dst[i] = capture_ring_sample((s_capture_ring_start + i) % kCaptureBufferSamples);
    }
    if (s_capture_ring_lock) {
        xSemaphoreGive(s_capture_ring_lock);
    }
    *out_byte_count = byte_count;
    return raw;
}

int16_t *snapshot_capture_audio_tail(
    size_t requested_samples,
    size_t *out_sample_count,
    uint64_t *out_end_sample = nullptr,
    uint64_t end_sample = UINT64_MAX
)
{
    if (out_sample_count) {
        *out_sample_count = 0;
    }
    if (out_end_sample) {
        *out_end_sample = 0;
    }
    if (
        !out_sample_count
        || !s_capture_ring
        || requested_samples == 0
    ) {
        return nullptr;
    }
    if (s_capture_ring_lock) {
        xSemaphoreTake(s_capture_ring_lock, portMAX_DELAY);
    }
    end_sample = std::min(end_sample, s_capture_ring_end_sample);
    const uint64_t oldest = s_capture_ring_end_sample - s_capture_ring_count;
    if (end_sample < oldest + (size_t)(kAudioSampleRate / 2)) {
        if (s_capture_ring_lock) {
            xSemaphoreGive(s_capture_ring_lock);
        }
        return nullptr;
    }
    const size_t available = static_cast<size_t>(end_sample - oldest);
    size_t sample_count = std::min(requested_samples, available);
    int16_t *copy = static_cast<int16_t *>(
        heap_caps_malloc(sample_count * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
    );
    if (!copy) {
        copy = static_cast<int16_t *>(heap_caps_malloc(sample_count * sizeof(int16_t), MALLOC_CAP_8BIT));
    }
    if (!copy) {
        if (s_capture_ring_lock) {
            xSemaphoreGive(s_capture_ring_lock);
        }
        ESP_LOGW(TAG, "wake verifier snapshot alloc failed samples=%u", (unsigned)sample_count);
        return nullptr;
    }
    size_t offset = available - sample_count;
    for (size_t i = 0; i < sample_count; i++) {
        copy[i] = capture_ring_sample((s_capture_ring_start + offset + i) % kCaptureBufferSamples);
    }
    if (out_end_sample) {
        *out_end_sample = end_sample;
    }
    if (s_capture_ring_lock) {
        xSemaphoreGive(s_capture_ring_lock);
    }
    *out_sample_count = sample_count;
    return copy;
}

uint64_t capture_audio_end_sample()
{
    if (s_capture_ring_lock) {
        xSemaphoreTake(s_capture_ring_lock, portMAX_DELAY);
    }
    uint64_t end_sample = s_capture_ring_end_sample;
    if (s_capture_ring_lock) {
        xSemaphoreGive(s_capture_ring_lock);
    }
    return end_sample;
}

size_t capture_audio_sample_count()
{
    if (s_capture_ring_lock) {
        xSemaphoreTake(s_capture_ring_lock, portMAX_DELAY);
    }
    size_t sample_count = s_capture_ring_count;
    if (s_capture_ring_lock) {
        xSemaphoreGive(s_capture_ring_lock);
    }
    return sample_count;
}

bool tater_server_host(char *out, size_t out_len)
{
    if (!out || out_len == 0) {
        return false;
    }
    out[0] = '\0';
    const char *server_url = tater_protocol_server_url();
    if (!server_url || !server_url[0]) {
        return false;
    }
    const char *host = std::strstr(server_url, "://");
    host = host ? host + 3 : server_url;
    while (*host == '/') {
        host++;
    }
    size_t used = 0;
    for (const char *p = host; *p && *p != '/' && *p != ':' && *p != '?' && *p != '#' && used + 1 < out_len; ++p) {
        out[used++] = *p;
    }
    out[used] = '\0';
    return used > 0;
}

void resolve_trainer_base_url(const char *base_url, char *out, size_t out_len)
{
    if (!out || out_len == 0) {
        return;
    }
    out[0] = '\0';
    if (!base_url || !base_url[0]) {
        return;
    }
    const char *marker = std::strstr(base_url, "://trainer.local");
    if (!marker) {
        std::snprintf(out, out_len, "%s", base_url);
        return;
    }
    char host[96];
    if (!tater_server_host(host, sizeof(host))) {
        std::snprintf(out, out_len, "%s", base_url);
        return;
    }
    const char *after_host = marker + std::strlen("://trainer.local");
    size_t prefix_len = (size_t)((marker + 3) - base_url);
    if (prefix_len >= out_len) {
        std::snprintf(out, out_len, "%s", base_url);
        return;
    }
    std::memcpy(out, base_url, prefix_len);
    out[prefix_len] = '\0';
    size_t used = std::strlen(out);
    std::snprintf(out + used, out_len - used, "%s%s", host, after_host);
}

void build_capture_upload_url(const char *base_url, char *out, size_t out_len)
{
    if (!out || out_len == 0) {
        return;
    }
    out[0] = '\0';
    if (!base_url || !base_url[0]) {
        return;
    }
    char resolved_base[256];
    resolve_trainer_base_url(base_url, resolved_base, sizeof(resolved_base));
    const char *base = resolved_base[0] ? resolved_base : base_url;
    if (std::strstr(base, kCaptureUploadPath) != nullptr) {
        std::snprintf(out, out_len, "%s", base);
        return;
    }
    size_t len = std::strlen(base);
    std::snprintf(out, out_len, "%s%s%s", base, len > 0 && base[len - 1] == '/' ? "" : "/", "api/upload_captured_audio_raw");
}

bool capture_upload_may_run()
{
    if (!tater_protocol_background_work_allowed()
        || s_boundary_session_running.load(std::memory_order_acquire)
        || tater_wake_engine_background_download_active()) {
        return false;
    }
    if (s_wake_verifier_lock) {
        xSemaphoreTake(s_wake_verifier_lock, portMAX_DELAY);
    }
    bool pending_verification = s_wake_verifier_pending;
    if (s_wake_verifier_lock) {
        xSemaphoreGive(s_wake_verifier_lock);
    }
    return !pending_verification;
}

void free_capture_upload(CaptureUploadRequest *request)
{
    if (request) {
        heap_caps_free(request->pcm_data);
        heap_caps_free(request);
    }
}

bool requeue_capture_upload(CaptureUploadRequest *request)
{
    CaptureUploadRequest *empty = nullptr;
    return s_pending_capture_upload.compare_exchange_strong(
        empty, request, std::memory_order_release, std::memory_order_relaxed
    );
}

void capture_upload_task(void *arg)
{
    CaptureUploadRequest *request = static_cast<CaptureUploadRequest *>(arg);
    bool task_with_caps = request && request->task_with_caps;
    if (!request) {
        vTaskDelete(nullptr);
        return;
    }

    bool ok = false;
    bool preempted = false;
    char sample_rate[16] = {0};
    char max_probability[24] = {0};
    char average_probability[24] = {0};
    char probability_cutoff[16] = {0};
    char peak_probability_cutoff[16] = {0};
    char rise_score[24] = {0};
    char active_windows[8] = {0};
    char min_active_windows[8] = {0};
    esp_err_t err = ESP_OK;
    size_t written_total = 0;
    int status_code = 0;
    esp_http_client_config_t cfg = {};
    cfg.url = request->upload_url;
    cfg.method = HTTP_METHOD_POST;
    cfg.timeout_ms = kCaptureUploadTimeoutMs;
    cfg.buffer_size = kCaptureHttpBufferSize;
    cfg.buffer_size_tx = kCaptureHttpBufferSize;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;

    esp_http_client_handle_t client = nullptr;
    if (!capture_upload_may_run()) {
        preempted = true;
        goto done;
    }
    client = esp_http_client_init(&cfg);
    if (!client) {
        set_capture_last_error("upload client init failed");
        goto done;
    }

    std::snprintf(sample_rate, sizeof(sample_rate), "%d", kAudioSampleRate);
    std::snprintf(max_probability, sizeof(max_probability), "%.6f", (double)request->max_probability);
    std::snprintf(average_probability, sizeof(average_probability), "%.6f", (double)request->average_probability);
    std::snprintf(probability_cutoff, sizeof(probability_cutoff), "%u", (unsigned)score_to_raw(request->probability_cutoff));
    std::snprintf(peak_probability_cutoff, sizeof(peak_probability_cutoff), "%u", (unsigned)score_to_raw(request->peak_probability_cutoff));
    std::snprintf(rise_score, sizeof(rise_score), "%.6f", (double)request->rise_score);
    std::snprintf(active_windows, sizeof(active_windows), "%u", (unsigned)request->active_window_count);
    std::snprintf(min_active_windows, sizeof(min_active_windows), "%u", (unsigned)request->min_active_windows);

    esp_http_client_set_header(client, "Content-Type", "application/octet-stream");
    esp_http_client_set_header(client, "X-Audio-Format", "pcm_s16le");
    esp_http_client_set_header(client, "X-Sample-Rate", sample_rate);
    esp_http_client_set_header(client, "X-Original-Name", "native_wake_capture.raw");
    esp_http_client_set_header(client, "X-Source-Device", request->source_device);
    esp_http_client_set_header(client, "X-Wake-Word", request->wake_word);
    esp_http_client_set_header(client, "X-Event-Type", request->event_type);
    esp_http_client_set_header(client, "X-Blocked-By-Vad", "false");
    esp_http_client_set_header(client, "X-Max-Probability", max_probability);
    esp_http_client_set_header(client, "X-Average-Probability", average_probability);
    esp_http_client_set_header(client, "X-Probability-Cutoff", probability_cutoff);
    esp_http_client_set_header(client, "X-Peak-Probability-Cutoff", peak_probability_cutoff);
    esp_http_client_set_header(client, "X-Active-Windows", active_windows);
    esp_http_client_set_header(client, "X-Min-Active-Windows", min_active_windows);
    esp_http_client_set_header(client, "X-Detection-Profile", request->detection_profile);
    esp_http_client_set_header(client, "X-Rise-Score", rise_score);
    esp_http_client_set_header(client, "X-Probability-History", request->probability_history);
    esp_http_client_set_header(client, "X-Notes", "tater native satellite");

    if (!capture_upload_may_run()) {
        preempted = true;
        goto done;
    }
    err = esp_http_client_open(client, request->byte_count);
    if (err != ESP_OK) {
        set_capture_last_error("upload open failed");
        ESP_LOGW(TAG, "trainer capture upload open failed url=%s err=%s", request->upload_url, esp_err_to_name(err));
        goto done;
    }

    while (written_total < request->byte_count) {
        if (!capture_upload_may_run()) {
            preempted = true;
            goto done;
        }
        size_t chunk = std::min(kCaptureUploadBufferSize, request->byte_count - written_total);
        int written = esp_http_client_write(client, reinterpret_cast<const char *>(request->pcm_data + written_total), chunk);
        if (written <= 0) {
            set_capture_last_error("upload write failed");
            ESP_LOGW(TAG, "trainer capture upload write failed event=%s", request->event_type);
            goto done;
        }
        written_total += (size_t)written;
        vTaskDelay(1);
    }

    (void)esp_http_client_fetch_headers(client);
    status_code = esp_http_client_get_status_code(client);
    if (status_code < 200 || status_code >= 300) {
        set_capture_last_error("upload http error");
        ESP_LOGW(TAG, "trainer capture upload failed status=%d event=%s", status_code, request->event_type);
        goto done;
    }

    ok = true;
    s_capture_upload_count++;
    std::snprintf(s_capture_last_event_type, sizeof(s_capture_last_event_type), "%s", request->event_type);
    set_capture_last_error("");
    ESP_LOGI(
        TAG,
        "trainer capture uploaded event=%s wake=%s bytes=%u avg=%.3f",
        request->event_type,
        request->wake_word,
        (unsigned)request->byte_count,
        (double)request->average_probability
    );
    tater_protocol_send_log("info", "trainer capture uploaded");

done:
    if (client) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
    if (preempted && requeue_capture_upload(request)) {
        s_capture_upload_deferred++;
        set_capture_last_error("upload deferred during voice activity");
        request = nullptr; // The bounded pending slot owns it again.
    } else if (!ok) {
        s_capture_upload_failures++;
        tater_protocol_send_log("warn", "trainer capture upload failed");
    }
    free_capture_upload(request);
    s_capture_upload_running = false;
    tater_task_delete_current(task_with_caps);
}

void poll_capture_upload()
{
#if TATER_BOARD_ATOM_ECHO
    if (s_atom_capture_pending_id.load() && esp_timer_get_time() >= s_atom_capture_deadline_us) {
        tater_wake_engine_capture_result(s_atom_capture_pending_id.load(), false, "controller capture timeout");
    }
    return;
#else
    uint32_t pending_capture = s_native_capture_pending_id.load();
    if (pending_capture && esp_timer_get_time() >= s_native_capture_deadline_us)
        tater_wake_engine_capture_result(pending_capture, false, "controller capture timeout");
    // Only the application poll consumes the pending slot. Producers publish
    // immutable PSRAM snapshots and never replace or free a published request.
    CaptureUploadRequest *request = s_pending_capture_upload.load(std::memory_order_acquire);
    int64_t now = esp_timer_get_time();
    if (request) {
        const tater_live_settings_t *settings = tater_live_settings_get();
        bool enabled = settings && (std::strcmp(request->event_type, "wake_detected") == 0
            ? settings->capture_wake_audio : settings->capture_close_misses);
        if (!enabled || now - request->queued_us >= kCaptureUploadMaxAgeUs) {
            request = s_pending_capture_upload.exchange(nullptr, std::memory_order_acq_rel);
            free_capture_upload(request);
            s_capture_upload_skipped++;
            set_capture_last_error(enabled ? "pending capture expired" : "capture disabled");
            return;
        }
    }
    if (!capture_upload_may_run()) {
        s_capture_idle_since_us = 0;
        return;
    }
    if (!s_capture_idle_since_us) {
        s_capture_idle_since_us = now;
    }
    if (!request || s_capture_upload_running.load(std::memory_order_acquire)
        || now - std::max(s_capture_idle_since_us, request->queued_us) < kCaptureUploadIdleUs
        || now < s_capture_retry_after_us) {
        return;
    }
    // Leave headroom for internal-only task/network bookkeeping. Optional
    // training must wait instead of taking the last usable internal block.
    if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < 4096
        || heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < 2048) {
        return;
    }
    s_capture_upload_running.store(true, std::memory_order_release);
    request = s_pending_capture_upload.exchange(nullptr, std::memory_order_acq_rel);
    BaseType_t created = pdFAIL;
#if (configSUPPORT_STATIC_ALLOCATION == 1)
    request->task_with_caps = true;
    created = xTaskCreatePinnedToCoreWithCaps(
        capture_upload_task, "wake_capture_up", 8192, request, 3, NULL, 0,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );
#endif
    if (created != pdPASS) {
        // No internal-stack fallback: retain one clip and retry from idle.
        if (!requeue_capture_upload(request)) {
            free_capture_upload(request);
        }
        s_capture_retry_after_us = now + kCaptureUploadRetryUs;
        s_capture_upload_deferred++;
        set_capture_last_error("upload PSRAM task create deferred");
        s_capture_upload_running.store(false, std::memory_order_release);
    }
#endif
}

#if TATER_BOARD_ATOM_ECHO
bool queue_atom_wake_audio(const tater_live_settings_t *settings, const char *event_type,
    const char *wake_word, bool verify, bool enforce, float maximum, float average,
    float cutoff, uint8_t active_windows, uint8_t minimum_windows,
    const char *profile, float peak_cutoff, float rise, const char *history)
{
    if (!settings || !settings->wake_audio_streaming) return false;
    bool capture = std::strcmp(event_type, "wake_detected") == 0
        ? settings->capture_wake_audio : settings->capture_close_misses;
    if (capture && s_atom_capture_pending_id.load()) { ++s_capture_upload_skipped; capture = false; }
    if (!verify && !capture) return false;
    tater_wake_audio_request_t request = {};
    if (s_capture_ring_lock) xSemaphoreTake(s_capture_ring_lock, portMAX_DELAY);
    size_t wanted = capture ? TATER_WAKE_AUDIO_MAX_SAMPLES : settings->wake_verifier_window_ms * 16U;
    request.sample_count = std::min<size_t>(std::min<size_t>(wanted, TATER_WAKE_AUDIO_MAX_SAMPLES), s_capture_ring_count);
    request.start_sample = s_capture_ring_end_sample - request.sample_count;
    if (s_capture_ring_lock) xSemaphoreGive(s_capture_ring_lock);
    if (request.sample_count < 8000) { if (capture) ++s_capture_upload_skipped; return false; }
    request.verification_samples = std::min<uint32_t>(settings->wake_verifier_window_ms * 16U, request.sample_count);
    if (verify) request.flags |= TATER_WAKE_AUDIO_VERIFY;
    if (enforce) request.flags |= TATER_WAKE_AUDIO_ENFORCE;
    if (capture) request.flags |= std::strcmp(event_type, "wake_detected") == 0
        ? TATER_WAKE_AUDIO_CAPTURE_WAKE : TATER_WAKE_AUDIO_CAPTURE_CLOSE;
    std::snprintf(request.wake_word, sizeof(request.wake_word), "%s", wake_word ? wake_word : "");
    std::snprintf(request.profile, sizeof(request.profile), "%s", profile ? profile : "");
    std::snprintf(request.probability_history, sizeof(request.probability_history), "%s", history ? history : "");
    request.maximum = maximum; request.average = average; request.cutoff = cutoff;
    request.peak_cutoff = peak_cutoff; request.rise = rise;
    request.active_windows = active_windows; request.minimum_windows = minimum_windows;
    if (s_wake_verifier_lock) xSemaphoreTake(s_wake_verifier_lock, portMAX_DELAY);
    if (++s_wake_verifier_generation == 0) ++s_wake_verifier_generation;
    request.request_id = s_wake_verifier_generation;
    if (verify) {
        s_wake_verifier_last_id = request.request_id;
        s_wake_verifier_completed_id = 0;
        s_wake_verifier_pending = enforce;
        s_wake_verifier_pending_id = enforce ? request.request_id : 0;
        s_wake_verifier_deadline_us = enforce ? esp_timer_get_time() + 2000000 : 0;
        std::snprintf(s_wake_verifier_pending_word, sizeof(s_wake_verifier_pending_word), "%s", request.wake_word);
        s_atom_verification_needed.store(enforce);
        s_atom_verification_accepted.store(true);
        s_atom_verification_done.store(!enforce);
    }
    if (s_wake_verifier_lock) xSemaphoreGive(s_wake_verifier_lock);
    if (capture) {
        s_atom_capture_deadline_us = esp_timer_get_time() + 30000000;
        s_atom_capture_pending_id.store(request.request_id);
        s_capture_upload_running.store(true);
    }
    bool queued = tater_protocol_queue_wake_audio(&request);
    if (!queued) tater_wake_engine_wake_audio_sent(request.request_id, false);
    return verify && enforce;
}
#endif

#if !TATER_BOARD_ATOM_ECHO
bool queue_native_wake_audio(const tater_live_settings_t *settings, const char *event_type,
    const char *wake_word, bool verify, bool enforce, float maximum, float average,
    float cutoff, uint8_t active_windows, uint8_t minimum_windows,
    const char *profile, float peak_cutoff, float rise, const char *history, uint64_t end_sample = UINT64_MAX)
{
    if (!settings || !settings->wake_audio_streaming || settings->wake_audio_streaming_version != 2) return false;
    bool capture = std::strcmp(event_type, "wake_detected") == 0
        ? settings->capture_wake_audio : settings->capture_close_misses;
    if (capture && (s_capture_upload_running.load() || s_pending_capture_upload.load())) {
        ++s_capture_upload_skipped;
        capture = false;
    }
    if (!verify && !capture) return false;
    size_t samples = 0;
    int16_t *pcm = nullptr;
    if (capture) {
        if (end_sample == UINT64_MAX) {
            size_t bytes = 0;
            pcm = reinterpret_cast<int16_t *>(snapshot_capture_audio(&bytes));
            samples = bytes / sizeof(int16_t);
        } else {
            pcm = snapshot_capture_audio_tail(kCaptureBufferSamples, &samples, nullptr, end_sample);
        }
        if (!pcm) { ++s_capture_upload_skipped; capture = false; }
    }
    // Optional training must not turn a larger allocation failure into a
    // skipped STT check. Fall back to just the configured verification tail.
    if (!pcm && verify) pcm = snapshot_capture_audio_tail(settings->wake_verifier_window_ms * 16U, &samples, nullptr, end_sample);
    if (!pcm) return false;
    tater_wake_audio_request_t request = {};
    request.sample_count = samples;
    request.verification_samples = verify ? std::min<size_t>(settings->wake_verifier_window_ms * 16U, samples) : 0;
    if (verify) request.flags |= TATER_WAKE_AUDIO_VERIFY;
    if (enforce) request.flags |= TATER_WAKE_AUDIO_ENFORCE;
    if (capture) request.flags |= std::strcmp(event_type, "wake_detected") == 0
        ? TATER_WAKE_AUDIO_CAPTURE_WAKE : TATER_WAKE_AUDIO_CAPTURE_CLOSE;
    std::snprintf(request.wake_word, sizeof(request.wake_word), "%s", wake_word ? wake_word : "");
    std::snprintf(request.profile, sizeof(request.profile), "%s", profile ? profile : "");
    std::snprintf(request.probability_history, sizeof(request.probability_history), "%s", history ? history : "");
    request.maximum = maximum; request.average = average; request.cutoff = cutoff;
    request.peak_cutoff = peak_cutoff; request.rise = rise;
    request.active_windows = active_windows; request.minimum_windows = minimum_windows;
    if (s_wake_verifier_lock) xSemaphoreTake(s_wake_verifier_lock, portMAX_DELAY);
    if (++s_wake_verifier_generation == 0) ++s_wake_verifier_generation;
    request.request_id = s_wake_verifier_generation;
    if (verify) {
        s_wake_verifier_last_id = request.request_id;
        s_wake_verifier_completed_id = 0;
        s_wake_verifier_pending = enforce;
        s_wake_verifier_pending_id = enforce ? request.request_id : 0;
        s_wake_verifier_deadline_us = enforce ? esp_timer_get_time() + 2000000 : 0;
        std::snprintf(s_wake_verifier_pending_word, sizeof(s_wake_verifier_pending_word), "%s", request.wake_word);
        std::snprintf(s_wake_verifier_last_reason, sizeof(s_wake_verifier_last_reason), "%s", "pending");
    }
    if (s_wake_verifier_lock) xSemaphoreGive(s_wake_verifier_lock);
    if (capture) {
        s_native_capture_deadline_us = esp_timer_get_time() + kCaptureUploadMaxAgeUs + 30000000;
        std::snprintf(s_native_capture_event, sizeof(s_native_capture_event), "%s", event_type);
        s_native_capture_pending_id.store(request.request_id);
        s_capture_upload_running.store(true);
    }
    if (!tater_protocol_queue_native_wake_audio(&request, pcm)) {
        heap_caps_free(pcm);
        tater_wake_engine_wake_audio_sent(request.request_id, false);
    }
    return verify && enforce;
}
#endif

void queue_capture_upload(
    const char *event_type,
    const char *wake_word,
    float max_probability,
    float average_probability,
    float probability_cutoff,
    uint8_t active_window_count,
    uint8_t min_active_windows,
    const char *detection_profile,
    float peak_probability_cutoff,
    float rise_score,
    const char *probability_history,
    uint64_t end_sample = UINT64_MAX
)
{
    const tater_live_settings_t *settings = tater_live_settings_get();
    if (!settings || !event_type || !event_type[0]) {
        return;
    }
#if TATER_BOARD_ATOM_ECHO
    // Successful wakes combine training and verification in one transmission.
    if (std::strcmp(event_type, "wake_detected") != 0)
        (void)queue_atom_wake_audio(settings, event_type, wake_word, false, false,
            max_probability, average_probability, probability_cutoff, active_window_count,
            min_active_windows, detection_profile, peak_probability_cutoff, rise_score, probability_history);
    return;
#endif
#if !TATER_BOARD_ATOM_ECHO
    if (settings->wake_audio_streaming && settings->wake_audio_streaming_version == 2) {
        // Wake detections combine both consumers in queue_wake_verification.
        if (std::strcmp(event_type, "wake_detected") != 0)
            (void)queue_native_wake_audio(settings, event_type, wake_word, false, false,
                max_probability, average_probability, probability_cutoff, active_window_count,
                min_active_windows, detection_profile, peak_probability_cutoff, rise_score, probability_history);
        return;
    }
#endif
    if (std::strcmp(event_type, "wake_detected") == 0 && !settings->capture_wake_audio) {
        return;
    }
    if (std::strcmp(event_type, "wake_detected") != 0 && !settings->capture_close_misses) {
        return;
    }
    if (s_capture_upload_running.load(std::memory_order_acquire)
        || s_pending_capture_upload.load(std::memory_order_acquire)) {
        s_capture_upload_skipped++;
        ESP_LOGW(TAG, "trainer capture already pending or uploading; skipped event=%s", event_type);
        return;
    }

    char upload_url[256];
    build_capture_upload_url(settings->trainer_app_url, upload_url, sizeof(upload_url));
    if (!upload_url[0]) {
        set_capture_last_error("trainer url missing");
        ESP_LOGW(TAG, "trainer capture skipped: trainer URL missing");
        return;
    }

    size_t byte_count = 0;
    uint8_t *pcm_data;
    if (end_sample == UINT64_MAX) {
        pcm_data = snapshot_capture_audio(&byte_count);
    } else {
        size_t samples = 0;
        pcm_data = reinterpret_cast<uint8_t *>(
            snapshot_capture_audio_tail(kCaptureBufferSamples, &samples, nullptr, end_sample));
        byte_count = samples * sizeof(int16_t);
    }
    if (!pcm_data || byte_count == 0) {
        set_capture_last_error("capture buffer empty");
        ESP_LOGW(TAG, "trainer capture skipped: capture buffer empty");
        return;
    }

    CaptureUploadRequest *request = static_cast<CaptureUploadRequest *>(
        heap_caps_calloc(1, sizeof(CaptureUploadRequest), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
    );
    if (!request) {
        heap_caps_free(pcm_data);
        set_capture_last_error("upload request alloc failed");
        ESP_LOGW(TAG, "trainer capture request alloc failed");
        return;
    }

    request->pcm_data = pcm_data;
    request->queued_us = esp_timer_get_time();
    request->byte_count = byte_count;
    std::snprintf(request->upload_url, sizeof(request->upload_url), "%s", upload_url);
    std::snprintf(request->source_device, sizeof(request->source_device), "%s", tater_protocol_device_name());
    std::snprintf(request->wake_word, sizeof(request->wake_word), "%s", wake_word && wake_word[0] ? wake_word : s_active_wake_word);
    std::snprintf(request->event_type, sizeof(request->event_type), "%s", event_type);
    std::snprintf(
        request->detection_profile,
        sizeof(request->detection_profile),
        "%s",
        detection_profile && detection_profile[0] ? detection_profile : s_last_detection_profile
    );
    std::snprintf(
        request->probability_history,
        sizeof(request->probability_history),
        "%s",
        probability_history ? probability_history : ""
    );
    request->max_probability = max_probability;
    request->average_probability = average_probability;
    request->probability_cutoff = probability_cutoff;
    request->peak_probability_cutoff = peak_probability_cutoff > 0.0f ? peak_probability_cutoff : probability_cutoff;
    request->rise_score = rise_score;
    request->active_window_count = active_window_count;
    request->min_active_windows = min_active_windows;

    // Preserve the wake clip now, before the rolling buffer changes, but do
    // not create an HTTP client or task until the complete voice turn is idle.
    if (s_capture_upload_running.load(std::memory_order_acquire)
        || !requeue_capture_upload(request)) {
        free_capture_upload(request);
        s_capture_upload_skipped++;
    }
}

void clear_pending_close_miss()
{
    s_pending_close_miss = {};
}

void flush_pending_close_miss()
{
    if (!s_pending_close_miss.active) {
        return;
    }
    int64_t now_us = esp_timer_get_time();
    if (now_us < s_pending_close_miss.due_us) {
        return;
    }
    const tater_live_settings_t *settings = tater_live_settings_get();
    if (!settings || !settings->capture_close_misses ||
        (s_last_close_miss_upload_us > 0 && (now_us - s_last_close_miss_upload_us) < kCloseMissUploadCooldownUs)) {
        clear_pending_close_miss();
        return;
    }
    PendingCloseMiss event = s_pending_close_miss;
    clear_pending_close_miss();
    s_last_close_miss_upload_us = now_us;
    queue_capture_upload(
        "close_miss",
        event.wake_word,
        event.max_probability,
        event.average_probability,
        event.probability_cutoff,
        event.active_window_count,
        event.min_active_windows,
        event.detection_profile,
        event.peak_probability_cutoff,
        event.rise_score,
        event.probability_history
    );
}

void maybe_queue_close_miss(
    const tater_live_settings_t *settings,
    const char *wake_word,
    float score,
    float average,
    float probability_cutoff,
    uint8_t active_window_count,
    uint8_t min_active_windows,
    const char *detection_profile,
    float peak_probability_cutoff,
    float rise_score,
    const char *probability_history
)
{
    if (!settings || !settings->capture_close_misses || average < settings->close_miss_threshold || average >= probability_cutoff) {
        return;
    }
    int64_t now_us = esp_timer_get_time();
    if (s_last_close_miss_upload_us > 0 && (now_us - s_last_close_miss_upload_us) < kCloseMissUploadCooldownUs) {
        return;
    }
    if (s_pending_close_miss.active && average <= s_pending_close_miss.average_probability) {
        return;
    }
    s_pending_close_miss.active = true;
    if (s_pending_close_miss.due_us <= 0 || now_us >= s_pending_close_miss.due_us) {
        s_pending_close_miss.due_us = now_us + kCloseMissConfirmationDelayUs;
    }
    std::snprintf(s_pending_close_miss.wake_word, sizeof(s_pending_close_miss.wake_word), "%s", wake_word ? wake_word : "");
    std::snprintf(
        s_pending_close_miss.detection_profile,
        sizeof(s_pending_close_miss.detection_profile),
        "%s",
        detection_profile && detection_profile[0] ? detection_profile : s_last_detection_profile
    );
    std::snprintf(
        s_pending_close_miss.probability_history,
        sizeof(s_pending_close_miss.probability_history),
        "%s",
        probability_history ? probability_history : ""
    );
    s_pending_close_miss.max_probability = score;
    s_pending_close_miss.average_probability = average;
    s_pending_close_miss.probability_cutoff = probability_cutoff;
    s_pending_close_miss.peak_probability_cutoff = peak_probability_cutoff;
    s_pending_close_miss.rise_score = rise_score;
    s_pending_close_miss.active_window_count = active_window_count;
    s_pending_close_miss.min_active_windows = min_active_windows;
}

bool resolve_model_url(const char *json_url, const char *model_ref, char *out, size_t out_len)
{
    if (!json_url || !model_ref || !model_ref[0] || !out || out_len == 0) {
        return false;
    }
    if (is_absolute_url(model_ref)) {
        std::snprintf(out, out_len, "%s", model_ref);
        return true;
    }

    char clean_base[256];
    std::snprintf(clean_base, sizeof(clean_base), "%s", json_url);
    for (char *p = clean_base; *p; ++p) {
        if (*p == '?' || *p == '#') {
            *p = '\0';
            break;
        }
    }

    if (model_ref[0] == '/') {
        const char *scheme = std::strstr(clean_base, "://");
        if (!scheme) {
            return false;
        }
        const char *host_start = scheme + 3;
        const char *host_end = std::strchr(host_start, '/');
        if (!host_end) {
            std::snprintf(out, out_len, "%s%s", clean_base, model_ref);
            return true;
        }
        size_t origin_len = static_cast<size_t>(host_end - clean_base);
        if (origin_len + std::strlen(model_ref) + 1 > out_len) {
            return false;
        }
        std::memcpy(out, clean_base, origin_len);
        out[origin_len] = '\0';
        std::strncat(out, model_ref, out_len - std::strlen(out) - 1);
        return true;
    }

    char *last_slash = std::strrchr(clean_base, '/');
    if (!last_slash) {
        return false;
    }
    *(last_slash + 1) = '\0';
    if (std::strlen(clean_base) + std::strlen(model_ref) + 1 > out_len) {
        return false;
    }
    std::snprintf(out, out_len, "%s%s", clean_base, model_ref);
    return true;
}

bool sha256_matches(const uint8_t *data, size_t size, const char *expected_hex)
{
    if (!expected_hex || !expected_hex[0]) {
        return true;
    }
    if (!data || std::strlen(expected_hex) != 64) {
        return false;
    }
    uint8_t digest[32];
    if (mbedtls_sha256(data, size, digest, 0) != 0) {
        return false;
    }
    char actual[65];
    for (size_t i = 0; i < sizeof(digest); i++) {
        std::snprintf(actual + (i * 2), 3, "%02x", digest[i]);
    }
    actual[64] = '\0';
    return strcasecmp(actual, expected_hex) == 0;
}

#if defined(TATER_ROOM_VERIFIER_ENABLED)
tater_verifier::Profile *load_room_profile(const uint8_t *data, size_t size,
        const DownloadedWakeModel &model)
{
    if (size != model.verifier_size || !model.verifier_sha256[0] || !model.model_sha256[0]
        || !sha256_matches(data, size, model.verifier_sha256)) {
        return nullptr;
    }
    auto *profile = static_cast<tater_verifier::Profile *>(heap_caps_malloc(
        sizeof(tater_verifier::Profile), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (profile && !tater_verifier::parse_profile(data, size, model.model_sha256, profile)) {
        heap_caps_free(profile);
        return nullptr;
    }
    return profile;
}

void parse_room_profile_reference(const cJSON *entry, const char *json_url, DownloadedWakeModel *model)
{
    if (!entry) return;
    const cJSON *type = cJSON_GetObjectItemCaseSensitive(entry, "type");
    const cJSON *version = cJSON_GetObjectItemCaseSensitive(entry, "version");
    const cJSON *file = cJSON_GetObjectItemCaseSensitive(entry, "model");
    const cJSON *size = cJSON_GetObjectItemCaseSensitive(entry, "model_size_bytes");
    const cJSON *sha = cJSON_GetObjectItemCaseSensitive(entry, "model_sha256");
    const cJSON *detector = cJSON_GetObjectItemCaseSensitive(entry, "detector_sha256");
    const cJSON *acoustic = cJSON_GetObjectItemCaseSensitive(entry, "acoustic_sha256");
    if (!cJSON_IsString(type) || std::strcmp(type->valuestring, "phone_path_verifier") != 0
        || !cJSON_IsNumber(version) || version->valuedouble != 1
        || !cJSON_IsNumber(size) || !std::isfinite(size->valuedouble)
        || size->valuedouble <= 0 || size->valuedouble > tater_verifier::kMaxProfileBytes
        || size->valuedouble != size->valueint
        || !cJSON_IsString(sha) || std::strlen(sha->valuestring) != 64
        || !cJSON_IsString(detector) || strcasecmp(detector->valuestring, model->model_sha256) != 0
        || !cJSON_IsString(acoustic) || std::strcmp(acoustic->valuestring, tater_verifier::kAcousticSha256) != 0
        || !cJSON_IsString(file) || !ends_with(file->valuestring, ".json")
        || !resolve_model_url(json_url, file->valuestring, model->verifier_url, sizeof(model->verifier_url))) {
        ESP_LOGW(TAG, "wake bundle verifier reference invalid");
        return;
    }
    std::snprintf(model->verifier_sha256, sizeof(model->verifier_sha256), "%s", sha->valuestring);
    model->verifier_size = static_cast<size_t>(size->valueint);
}
#endif

bool parse_wake_model_json(const char *json_url, const uint8_t *json_data, size_t json_size, DownloadedWakeModel *model)
{
    if (!json_data || json_size == 0 || !model) {
        return false;
    }
    cJSON *root = cJSON_ParseWithLength(reinterpret_cast<const char *>(json_data), json_size);
    if (!root) {
        set_last_error("wake model json parse failed");
        ESP_LOGE(TAG, "wake model json parse failed url=%s", json_url ? json_url : "");
        return false;
    }

    const cJSON *schema_version = cJSON_GetObjectItem(root, "schema_version");
    const cJSON *micro = cJSON_GetObjectItem(root, "micro_wake_word");
    bool is_bundle = cJSON_IsNumber(schema_version)
        && schema_version->valueint >= 4
        && cJSON_IsObject(micro);
    const cJSON *wake_word = cJSON_GetObjectItem(root, is_bundle ? "key" : "wake_word");
    const cJSON *label = cJSON_GetObjectItem(is_bundle ? micro : root, "label");
    const cJSON *model_item = cJSON_GetObjectItem(is_bundle ? micro : root, "model");
    if (!cJSON_IsString(model_item) || !model_item->valuestring || !model_item->valuestring[0]) {
        model_item = cJSON_GetObjectItem(is_bundle ? micro : root, "model_url");
    }
    if (!cJSON_IsString(model_item) || !model_item->valuestring || !model_item->valuestring[0]) {
        cJSON_Delete(root);
        set_last_error("wake model json missing model");
        ESP_LOGE(TAG, "wake model json missing model url=%s", json_url ? json_url : "");
        return false;
    }

    if (cJSON_IsString(wake_word) && wake_word->valuestring && wake_word->valuestring[0]) {
        std::snprintf(model->id, sizeof(model->id), "%s", wake_word->valuestring);
    } else {
        id_from_url(model_item->valuestring, model->id, sizeof(model->id));
    }
    if (cJSON_IsString(label) && label->valuestring && label->valuestring[0]) {
        std::snprintf(model->label, sizeof(model->label), "%s", label->valuestring);
    } else {
        std::snprintf(model->label, sizeof(model->label), "%s", model->id);
    }
    char model_ref[256];
    std::snprintf(model_ref, sizeof(model_ref), "%s", model_item->valuestring);
    bool resolved = resolve_model_url(json_url, model_ref, model->model_url, sizeof(model->model_url));
    std::snprintf(model->source_url, sizeof(model->source_url), "%s", json_url ? json_url : "");
    if (is_bundle) {
        const cJSON *model_size = cJSON_GetObjectItem(micro, "model_size_bytes");
        const cJSON *model_sha = cJSON_GetObjectItem(micro, "model_sha256");
        if (!cJSON_IsNumber(model_size) || model_size->valuedouble <= 0
                || !cJSON_IsString(model_sha) || !model_sha->valuestring
                || std::strlen(model_sha->valuestring) != 64) {
            cJSON_Delete(root);
            set_last_error("wake bundle mww integrity missing");
            return false;
        }
        model->expected_model_size = static_cast<size_t>(model_size->valuedouble);
        std::snprintf(model->model_sha256, sizeof(model->model_sha256), "%s", model_sha->valuestring);
#if defined(TATER_ROOM_VERIFIER_ENABLED)
        if (schema_version->valuedouble == 4) {
            parse_room_profile_reference(cJSON_GetObjectItemCaseSensitive(root, "wake_verifier"), json_url, model);
        }
#endif
        const cJSON *boundary = cJSON_GetObjectItem(root, "wake_boundary");
        if (cJSON_IsObject(boundary)) {
            const cJSON *type = cJSON_GetObjectItem(boundary, "type");
            const cJSON *boundary_model = cJSON_GetObjectItem(boundary, "model");
            const cJSON *boundary_size = cJSON_GetObjectItem(boundary, "model_size_bytes");
            const cJSON *boundary_sha = cJSON_GetObjectItem(boundary, "model_sha256");
            const cJSON *format = cJSON_GetObjectItem(boundary, "model_format");
            const cJSON *quantization = cJSON_GetObjectItem(boundary, "quantization");
            const cJSON *sample_rate = cJSON_GetObjectItem(boundary, "sample_rate");
            const cJSON *threshold = cJSON_GetObjectItem(boundary, "threshold");
            const cJSON *tensor_arena_size = cJSON_GetObjectItem(boundary, "tensor_arena_size");
            const cJSON *search_before = cJSON_GetObjectItem(boundary, "search_before_ms");
            const cJSON *search_after = cJSON_GetObjectItem(boundary, "search_after_ms");
            const cJSON *endpoint_offset = cJSON_GetObjectItem(boundary, "endpoint_offset_ms");
            const cJSON *frontend = cJSON_GetObjectItem(boundary, "frontend");
            const cJSON *frontend_name = cJSON_GetObjectItem(frontend, "name");
            const cJSON *frontend_sample_rate = cJSON_GetObjectItem(frontend, "sample_rate");
            const cJSON *feature_duration = cJSON_GetObjectItem(frontend, "feature_duration_ms");
            const cJSON *feature_step = cJSON_GetObjectItem(frontend, "feature_step_ms");
            const cJSON *feature_size = cJSON_GetObjectItem(frontend, "feature_size");
            const cJSON *input_frames = cJSON_GetObjectItem(frontend, "input_feature_frames");
            const cJSON *lower_band = cJSON_GetObjectItem(frontend, "lower_band_limit");
            const cJSON *upper_band = cJSON_GetObjectItem(frontend, "upper_band_limit");
            bool frontend_ok = cJSON_IsObject(frontend)
                && cJSON_IsString(frontend_name) && std::strcmp(frontend_name->valuestring, "tflm_microfrontend") == 0
                && cJSON_IsNumber(frontend_sample_rate) && frontend_sample_rate->valueint == kAudioSampleRate
                && cJSON_IsNumber(feature_duration) && feature_duration->valueint == kFeatureDurationMs
                && cJSON_IsNumber(feature_step) && feature_step->valueint == kFeatureStepMs
                && cJSON_IsNumber(feature_size) && feature_size->valueint == kFeatureSize
                && cJSON_IsNumber(input_frames) && input_frames->valueint == kWakeInputFeatureFrames
                && cJSON_IsNumber(lower_band) && std::fabs(lower_band->valuedouble - kFilterbankLowerBandLimit) < 0.01
                && cJSON_IsNumber(upper_band) && std::fabs(upper_band->valuedouble - kFilterbankUpperBandLimit) < 0.01;
            bool contract_ok = cJSON_IsString(type) && std::strcmp(type->valuestring, "wake_word_end") == 0
                && cJSON_IsString(boundary_model) && boundary_model->valuestring && boundary_model->valuestring[0]
                && cJSON_IsNumber(boundary_size) && boundary_size->valuedouble > 0
                && cJSON_IsString(boundary_sha) && boundary_sha->valuestring && std::strlen(boundary_sha->valuestring) == 64
                && cJSON_IsString(format) && std::strcmp(format->valuestring, "tflite_stream_state_internal_quant") == 0
                && cJSON_IsString(quantization) && std::strcmp(quantization->valuestring, "int8") == 0
                && cJSON_IsNumber(sample_rate) && sample_rate->valueint == kAudioSampleRate
                && cJSON_IsNumber(threshold) && threshold->valuedouble > 0.0 && threshold->valuedouble <= 1.0
                && cJSON_IsNumber(tensor_arena_size) && tensor_arena_size->valueint > 0
                && tensor_arena_size->valueint <= 64 * 1024
                && cJSON_IsNumber(search_before) && search_before->valueint > 0 && search_before->valueint <= 2000
                && cJSON_IsNumber(search_after) && search_after->valueint >= 0 && search_after->valueint <= 500
                && frontend_ok;
            if (!contract_ok || !resolve_model_url(
                    json_url,
                    boundary_model->valuestring,
                    model->boundary_model_url,
                    sizeof(model->boundary_model_url))) {
                cJSON_Delete(root);
                set_last_error("wake bundle boundary contract invalid");
                return false;
            }
            model->has_boundary = true;
            model->expected_boundary_size = static_cast<size_t>(boundary_size->valuedouble);
            std::snprintf(model->boundary_sha256, sizeof(model->boundary_sha256), "%s", boundary_sha->valuestring);
            model->boundary_threshold = static_cast<float>(threshold->valuedouble);
            model->boundary_search_before_ms = search_before->valueint;
            model->boundary_search_after_ms = search_after->valueint;
            model->boundary_endpoint_offset_ms = cJSON_IsNumber(endpoint_offset) ? endpoint_offset->valueint : 0;
        }
    }
    cJSON_Delete(root);
    if (!resolved) {
        set_last_error("wake model url resolve failed");
        ESP_LOGE(TAG, "wake model url resolve failed base=%s ref=%s", json_url ? json_url : "", model_ref);
        return false;
    }
    return true;
}

bool save_cached_custom_wake_model(const DownloadedWakeModel *model
#if defined(TATER_ROOM_VERIFIER_ENABLED)
    , const uint8_t *profile_data
#endif
)
{
#if TATER_BOARD_ATOM_ECHO
    if (!model || !model->data || !model->size) return false;
    DownloadedWakeModel metadata = *model;
    metadata.data = metadata.boundary_data = nullptr;
    bool ok = tater_atom_model_store_commit(&metadata, sizeof(metadata), model->size, model->boundary_size);
    if (ok) s_custom_cache_writes++; else s_custom_cache_failures++;
    return ok;
#else
    if (!model || !model->data || model->size == 0 || !model->source_url[0]) {
        return false;
    }
    cJSON *meta = cJSON_CreateObject();
    if (!meta) {
        return false;
    }
    cJSON_AddStringToObject(meta, "source_url", model->source_url);
    cJSON_AddStringToObject(meta, "model_url", model->model_url);
    cJSON_AddStringToObject(meta, "id", model->id);
    cJSON_AddStringToObject(meta, "label", model->label);
    cJSON_AddNumberToObject(meta, "size", (double)model->size);
    cJSON_AddBoolToObject(meta, "has_boundary", model->has_boundary);
    if (model->has_boundary) {
        cJSON_AddStringToObject(meta, "boundary_model_url", model->boundary_model_url);
        cJSON_AddNumberToObject(meta, "boundary_size", (double)model->boundary_size);
        cJSON_AddNumberToObject(meta, "boundary_threshold", model->boundary_threshold);
        cJSON_AddNumberToObject(meta, "boundary_search_before_ms", model->boundary_search_before_ms);
        cJSON_AddNumberToObject(meta, "boundary_search_after_ms", model->boundary_search_after_ms);
        cJSON_AddNumberToObject(meta, "boundary_endpoint_offset_ms", model->boundary_endpoint_offset_ms);
    }

    std::remove(kWakeModelCacheDataPath);
    std::remove(kWakeBoundaryCacheDataPath);
    std::remove(kWakeModelCacheMetaPath);
#if defined(TATER_ROOM_VERIFIER_ENABLED)
    std::remove(kWakeVerifierCachePath);
#endif
    bool data_ok = write_cache_file_atomic(kWakeModelCacheDataPath, model->data, model->size);
#if defined(TATER_ROOM_VERIFIER_ENABLED)
    if (!data_ok && tater_room_verifier::evict_cached_assets()) {
        data_ok = write_cache_file_atomic(kWakeModelCacheDataPath, model->data, model->size);
    }
#endif
    if (!data_ok) {
        ESP_LOGW(TAG, "wake model cache data write failed; formatting cache and retrying");
        if (tater_cache_format() == ESP_OK) {
            // Formatting also removed the downloaded wake sound. Let the
            // normal preload poll fetch it again before the next activation.
            if (s_wake_sound_lock) xSemaphoreTake(s_wake_sound_lock, portMAX_DELAY);
            s_requested_wake_sound_url[0] = '\0';
            s_wake_sound_download_retry_after_us = 0;
            s_wake_sound_download_deferred_for_ota = false;
            if (s_wake_sound_lock) xSemaphoreGive(s_wake_sound_lock);
            data_ok = write_cache_file_atomic(kWakeModelCacheDataPath, model->data, model->size);
        }
    }
    if (data_ok && model->has_boundary) {
        data_ok = model->boundary_data && model->boundary_size > 0
            && write_cache_file_atomic(kWakeBoundaryCacheDataPath, model->boundary_data, model->boundary_size);
#if defined(TATER_ROOM_VERIFIER_ENABLED)
        if (!data_ok && model->boundary_data && tater_room_verifier::evict_cached_assets()) {
            data_ok = write_cache_file_atomic(kWakeBoundaryCacheDataPath, model->boundary_data, model->boundary_size);
        }
#endif
    }
#if defined(TATER_ROOM_VERIFIER_ENABLED)
    bool verifier_saved = false;
    if (data_ok && model->verifier_profile && profile_data) {
        verifier_saved = write_cache_file_atomic(kWakeVerifierCachePath, profile_data, model->verifier_size);
        if (!verifier_saved && tater_room_verifier::evict_cached_assets()) {
            verifier_saved = write_cache_file_atomic(kWakeVerifierCachePath, profile_data, model->verifier_size);
        }
        if (verifier_saved) {
            cJSON_AddStringToObject(meta, "detector_sha256", model->model_sha256);
            cJSON_AddStringToObject(meta, "verifier_sha256", model->verifier_sha256);
            cJSON_AddNumberToObject(meta, "verifier_size", model->verifier_size);
        }
    }
    cJSON_AddBoolToObject(meta, "verifier_checked", model->verifier_size == 0 || verifier_saved);
#endif
    bool ok = data_ok && write_cache_json_atomic(kWakeModelCacheMetaPath, meta);
    cJSON_Delete(meta);
    if (ok) {
        s_custom_cache_writes++;
        ESP_LOGI(TAG, "wake model cached source=%s bytes=%u", model->source_url, (unsigned)model->size);
    } else {
        s_custom_cache_failures++;
        ESP_LOGW(TAG, "wake model cache write failed source=%s", model->source_url);
    }
    return ok;
#endif
}

bool load_cached_custom_wake_model(const char *url)
{
#if TATER_BOARD_ATOM_ECHO
    auto cached = allocate_downloaded_wake_model();
    if (!cached || !url || !tater_atom_model_store_read(cached.get(), sizeof(*cached))) return false;
    cached->source_url[sizeof(cached->source_url) - 1] = 0;
    if (std::strcmp(cached->source_url, url) != 0) return false;
    cached->data = cached->boundary_data = nullptr;
    if (tater_atom_model_store_map(cached->size, cached->has_boundary ? cached->boundary_size : 0,
            &cached->data, &cached->boundary_data) != ESP_OK
            || !sha256_matches(cached->data, cached->size, cached->model_sha256)
            || (cached->has_boundary && !sha256_matches(cached->boundary_data, cached->boundary_size, cached->boundary_sha256))) return false;
    if (!configure_downloaded_wake_model(cached.get())) return false;
    s_custom_cache_hits++;
    ESP_LOGI(TAG, "wake model loaded from mapped flash cache source=%s", url);
    return true;
#else
    if (!url || !url[0] || !tater_cache_ready()) {
        return false;
    }

    uint8_t *meta_data = nullptr;
    size_t meta_size = 0;
    if (!read_cache_file(kWakeModelCacheMetaPath, 2048, true, &meta_data, &meta_size)) {
        return false;
    }

    cJSON *meta = cJSON_ParseWithLength(reinterpret_cast<const char *>(meta_data), meta_size);
    heap_caps_free(meta_data);
    if (!meta) {
        s_custom_cache_failures++;
        return false;
    }

    const cJSON *source_url = cJSON_GetObjectItem(meta, "source_url");
    const cJSON *id = cJSON_GetObjectItem(meta, "id");
    const cJSON *label = cJSON_GetObjectItem(meta, "label");
    const cJSON *has_boundary = cJSON_GetObjectItem(meta, "has_boundary");
    if (!cJSON_IsString(source_url) || !source_url->valuestring || std::strcmp(source_url->valuestring, url) != 0) {
        cJSON_Delete(meta);
        return false;
    }

    auto cached = allocate_downloaded_wake_model();
    if (!cached) {
        cJSON_Delete(meta);
        s_custom_cache_failures++;
        set_last_error("cached wake metadata allocation failed");
        return false;
    }
    std::snprintf(cached->id, sizeof(cached->id), "%s", cJSON_IsString(id) && id->valuestring && id->valuestring[0] ? id->valuestring : "custom_url");
    std::snprintf(cached->label, sizeof(cached->label), "%s", cJSON_IsString(label) && label->valuestring && label->valuestring[0] ? label->valuestring : cached->id);
    std::snprintf(cached->source_url, sizeof(cached->source_url), "%s", url);
    cached->has_boundary = cJSON_IsTrue(has_boundary);
    if (cached->has_boundary) {
        const cJSON *threshold = cJSON_GetObjectItem(meta, "boundary_threshold");
        const cJSON *search_before = cJSON_GetObjectItem(meta, "boundary_search_before_ms");
        const cJSON *search_after = cJSON_GetObjectItem(meta, "boundary_search_after_ms");
        const cJSON *endpoint_offset = cJSON_GetObjectItem(meta, "boundary_endpoint_offset_ms");
        cached->boundary_threshold = cJSON_IsNumber(threshold) ? (float)threshold->valuedouble : kBoundaryDefaultThreshold;
        cached->boundary_search_before_ms = cJSON_IsNumber(search_before) ? search_before->valueint : kBoundaryDefaultSearchBeforeMs;
        cached->boundary_search_after_ms = cJSON_IsNumber(search_after) ? search_after->valueint : kBoundaryDefaultSearchAfterMs;
        cached->boundary_endpoint_offset_ms = cJSON_IsNumber(endpoint_offset) ? endpoint_offset->valueint : 0;
    }
#if defined(TATER_ROOM_VERIFIER_ENABLED)
    // Use the older cached detector immediately, then refresh its bundle once
    // this boot so upgrades discover the optional profile.
    cached->refresh_verifier = !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(meta, "verifier_checked"))
        && !ends_with(url, ".tflite");
    const cJSON *detector_sha = cJSON_GetObjectItemCaseSensitive(meta, "detector_sha256");
    const cJSON *verifier_sha = cJSON_GetObjectItemCaseSensitive(meta, "verifier_sha256");
    const cJSON *verifier_size = cJSON_GetObjectItemCaseSensitive(meta, "verifier_size");
    if (cJSON_IsString(detector_sha) && std::strlen(detector_sha->valuestring) == 64
        && cJSON_IsString(verifier_sha) && std::strlen(verifier_sha->valuestring) == 64
        && cJSON_IsNumber(verifier_size) && verifier_size->valueint > 0
        && static_cast<size_t>(verifier_size->valueint) <= tater_verifier::kMaxProfileBytes
        && verifier_size->valuedouble == verifier_size->valueint) {
        std::snprintf(cached->model_sha256, sizeof(cached->model_sha256), "%s", detector_sha->valuestring);
        std::snprintf(cached->verifier_sha256, sizeof(cached->verifier_sha256), "%s", verifier_sha->valuestring);
        cached->verifier_size = verifier_size->valueint;
    }
#endif
    cJSON_Delete(meta);

    if (!read_cache_file(kWakeModelCacheDataPath, kWakeDownloadedModelMaxBytes, false, &cached->data, &cached->size)) {
        s_custom_cache_failures++;
        return false;
    }
    if (!tflite::GetModel(cached->data) || tflite::GetModel(cached->data)->version() != TFLITE_SCHEMA_VERSION) {
        s_custom_cache_failures++;
        ESP_LOGW(TAG, "cached wake model schema mismatch source=%s", url);
        return false;
    }

    if (cached->has_boundary) {
        if (!read_cache_file(
                kWakeBoundaryCacheDataPath,
                kWakeDownloadedModelMaxBytes,
                false,
                &cached->boundary_data,
                &cached->boundary_size)
                || !tflite::GetModel(cached->boundary_data)
                || tflite::GetModel(cached->boundary_data)->version() != TFLITE_SCHEMA_VERSION) {
            s_custom_cache_failures++;
            ESP_LOGW(TAG, "cached wake boundary invalid source=%s", url);
            return false;
        }
    }
#if defined(TATER_ROOM_VERIFIER_ENABLED)
    if (cached->verifier_size && sha256_matches(cached->data, cached->size, cached->model_sha256)) {
        uint8_t *profile_data = nullptr;
        size_t size = 0;
        if (read_cache_file(kWakeVerifierCachePath, tater_verifier::kMaxProfileBytes,
                false, &profile_data, &size)) {
            cached->verifier_profile = load_room_profile(profile_data, size, *cached);
            heap_caps_free(profile_data);
        }
    }
#endif
    const size_t model_size = cached->size;
    if (!configure_downloaded_wake_model(cached.get())) {
        s_custom_cache_failures++;
        return false;
    }
    s_custom_cache_hits++;
    set_last_error("wake model cache loaded");
    ESP_LOGI(TAG, "wake model cache loaded id=%s source=%s bytes=%u", cached->id, url, (unsigned)model_size);
    return true;
#endif
}

bool cached_wake_sound_matches(const char *url)
{
    if (!url || !url[0] || !tater_cache_ready()) {
        return false;
    }

    uint8_t *meta_data = nullptr;
    size_t meta_size = 0;
    if (!read_cache_file(kWakeSoundCacheMetaPath, 1024, true, &meta_data, &meta_size)) {
        return false;
    }
    cJSON *meta = cJSON_ParseWithLength(reinterpret_cast<const char *>(meta_data), meta_size);
    heap_caps_free(meta_data);
    if (!meta) {
        s_wake_sound_cache_failures++;
        return false;
    }
    const cJSON *source_url = cJSON_GetObjectItem(meta, "source_url");
    bool matches = cJSON_IsString(source_url) && source_url->valuestring && std::strcmp(source_url->valuestring, url) == 0;
    cJSON_Delete(meta);
    return matches;
}

bool cached_wake_sound_load(const char *url, uint8_t **out_data, size_t *out_size)
{
    if (out_data) {
        *out_data = nullptr;
    }
    if (out_size) {
        *out_size = 0;
    }
    if (!url || !url[0] || !out_data || !out_size || !cached_wake_sound_matches(url)) {
        return false;
    }

    if (!read_cache_file(kWakeSoundCacheDataPath, kWakeDownloadedSoundMaxBytes, false, out_data, out_size)) {
        s_wake_sound_cache_failures++;
        return false;
    }
    s_wake_sound_cache_hits++;
    ESP_LOGI(TAG, "wake sound cache loaded source=%s bytes=%u", url, (unsigned)*out_size);
    return true;
}

bool cached_wake_sound_save(const char *url, const uint8_t *data, size_t size)
{
    if (!url || !url[0] || !data || size == 0) {
        return false;
    }
    cJSON *meta = cJSON_CreateObject();
    if (!meta) {
        return false;
    }
    cJSON_AddStringToObject(meta, "source_url", url);
    cJSON_AddNumberToObject(meta, "size", (double)size);
    bool data_ok = write_cache_file_atomic(kWakeSoundCacheDataPath, data, size);
#if defined(TATER_ROOM_VERIFIER_ENABLED)
    if (!data_ok && tater_room_verifier::evict_cached_assets()) {
        data_ok = write_cache_file_atomic(kWakeSoundCacheDataPath, data, size);
    }
#endif
    bool ok = data_ok && write_cache_json_atomic(kWakeSoundCacheMetaPath, meta);
    cJSON_Delete(meta);
    if (ok) {
        s_wake_sound_cache_writes++;
        ESP_LOGI(TAG, "wake sound cached source=%s bytes=%u", url, (unsigned)size);
    } else {
        s_wake_sound_cache_failures++;
        ESP_LOGW(TAG, "wake sound cache write failed source=%s", url);
    }
    return ok;
}

void set_wake_sound_download_running(bool running, const char *url)
{
    if (s_wake_sound_lock) {
        xSemaphoreTake(s_wake_sound_lock, portMAX_DELAY);
    }
    s_wake_sound_download_running = running;
    std::snprintf(s_downloading_wake_sound_url, sizeof(s_downloading_wake_sound_url), "%s", running && url ? url : "");
    if (s_wake_sound_lock) {
        xSemaphoreGive(s_wake_sound_lock);
    }
}

void wake_sound_download_task(void *arg)
{
    WakeSoundDownloadRequest *request = static_cast<WakeSoundDownloadRequest *>(arg);
    char requested_url[sizeof(request->url)] = {0};
    bool task_with_caps = false;
    if (request) {
        std::snprintf(requested_url, sizeof(requested_url), "%s", request->url);
        task_with_caps = request->task_with_caps;
        heap_caps_free(request);
    }

    uint8_t *data = nullptr;
    size_t size = 0;
    bool deferred_for_ota = false;
    ESP_LOGI(TAG, "wake sound custom download starting url=%s", requested_url);
    tater_protocol_send_log("info", "wake sound download starting");
    bool ok = http_download_to_memory(
        requested_url,
        kWakeDownloadedSoundMaxBytes,
        false,
        &data,
        &size,
        &deferred_for_ota
    );
    if (ok && !tater_background_download_allowed(tater_ota_is_running())) {
        ok = false;
        deferred_for_ota = true;
    }
    if (ok) {
        ok = cached_wake_sound_save(requested_url, data, size);
    }
    if (ok) {
        if (s_wake_sound_lock) {
            xSemaphoreTake(s_wake_sound_lock, portMAX_DELAY);
        }
        s_wake_sound_download_deferred_for_ota = false;
        s_wake_sound_download_retry_after_us = 0;
        if (s_wake_sound_lock) {
            xSemaphoreGive(s_wake_sound_lock);
        }
        tater_protocol_send_log("info", "wake sound cached");
    } else if (deferred_for_ota) {
        if (s_wake_sound_lock) {
            xSemaphoreTake(s_wake_sound_lock, portMAX_DELAY);
        }
        s_wake_sound_download_deferred_for_ota = true;
        s_wake_sound_download_retry_after_us = 0;
        if (s_wake_sound_lock) {
            xSemaphoreGive(s_wake_sound_lock);
        }
        tater_protocol_send_log("info", "wake sound download deferred during OTA");
        ESP_LOGI(TAG, "wake sound download deferred during OTA url=%s", requested_url);
    } else {
        s_wake_sound_download_failures++;
        if (s_wake_sound_lock) {
            xSemaphoreTake(s_wake_sound_lock, portMAX_DELAY);
        }
        s_requested_wake_sound_url[0] = '\0';
        s_wake_sound_download_retry_after_us = esp_timer_get_time() + kWakeDownloadRetryDelayUs;
        if (s_wake_sound_lock) {
            xSemaphoreGive(s_wake_sound_lock);
        }
        char message[192];
        std::snprintf(
            message,
            sizeof(message),
            "wake sound download failed psram=%u internal=%u largest_internal=%u",
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)
        );
        tater_protocol_send_log("warn", message);
        ESP_LOGW(TAG, "%s url=%s", message, requested_url);
    }
    if (data) {
        heap_caps_free(data);
    }
    set_wake_sound_download_running(false, "");
    tater_task_delete_current(task_with_caps);
}

BaseType_t create_wake_sound_download_task(WakeSoundDownloadRequest *request)
{
    if (!request) {
        return pdFAIL;
    }
#if (configSUPPORT_STATIC_ALLOCATION == 1)
    request->task_with_caps = true;
    return xTaskCreatePinnedToCoreWithCaps(
        wake_sound_download_task,
        "wake_sound_dl",
        6144,
        request,
        3,
        NULL,
        1,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );
#else
    request->task_with_caps = false;
    return pdFAIL;
#endif
}

bool start_wake_sound_download(const char *url)
{
    if (!url || !url[0]) {
        return false;
    }
    if (!tater_background_download_allowed(tater_ota_is_running())) {
        if (s_wake_sound_lock) {
            xSemaphoreTake(s_wake_sound_lock, portMAX_DELAY);
        }
        bool first_defer = !s_wake_sound_download_deferred_for_ota;
        std::snprintf(s_requested_wake_sound_url, sizeof(s_requested_wake_sound_url), "%s", url);
        s_wake_sound_download_deferred_for_ota = true;
        s_wake_sound_download_retry_after_us = 0;
        if (s_wake_sound_lock) {
            xSemaphoreGive(s_wake_sound_lock);
        }
        if (first_defer) {
            ESP_LOGI(TAG, "wake sound download queued until OTA completes url=%s", url);
            tater_protocol_send_log("info", "wake sound download queued until OTA completes");
        }
        return true;
    }
    bool model_download_running = false;
    if (s_custom_model_lock) {
        xSemaphoreTake(s_custom_model_lock, portMAX_DELAY);
    }
    model_download_running = s_custom_download_running;
    if (s_custom_model_lock) {
        xSemaphoreGive(s_custom_model_lock);
    }
    if (model_download_running) {
        return false;
    }
    if (s_wake_sound_lock) {
        xSemaphoreTake(s_wake_sound_lock, portMAX_DELAY);
    }
    bool already_running = s_wake_sound_download_running;
    bool already_requested = std::strcmp(s_requested_wake_sound_url, url) == 0;
    int64_t retry_after_us = s_wake_sound_download_retry_after_us;
    if (already_running) {
        if (s_wake_sound_lock) {
            xSemaphoreGive(s_wake_sound_lock);
        }
        return already_requested;
    }
    if (esp_timer_get_time() < retry_after_us) {
        if (s_wake_sound_lock) {
            xSemaphoreGive(s_wake_sound_lock);
        }
        return false;
    }
    std::snprintf(s_requested_wake_sound_url, sizeof(s_requested_wake_sound_url), "%s", url);
    s_wake_sound_download_running = true;
    s_wake_sound_download_deferred_for_ota = false;
    s_wake_sound_download_retry_after_us = 0;
    std::snprintf(s_downloading_wake_sound_url, sizeof(s_downloading_wake_sound_url), "%s", url);
    if (s_wake_sound_lock) {
        xSemaphoreGive(s_wake_sound_lock);
    }

    WakeSoundDownloadRequest *request = static_cast<WakeSoundDownloadRequest *>(heap_caps_calloc(1, sizeof(WakeSoundDownloadRequest), MALLOC_CAP_8BIT));
    if (!request) {
        set_wake_sound_download_running(false, "");
        if (s_wake_sound_lock) {
            xSemaphoreTake(s_wake_sound_lock, portMAX_DELAY);
        }
        s_requested_wake_sound_url[0] = '\0';
        s_wake_sound_download_retry_after_us = esp_timer_get_time() + kWakeDownloadRetryDelayUs;
        if (s_wake_sound_lock) {
            xSemaphoreGive(s_wake_sound_lock);
        }
        return false;
    }
    std::snprintf(request->url, sizeof(request->url), "%s", url);
    BaseType_t created = create_wake_sound_download_task(request);
    if (created != pdPASS) {
        heap_caps_free(request);
        set_wake_sound_download_running(false, "");
        if (s_wake_sound_lock) {
            xSemaphoreTake(s_wake_sound_lock, portMAX_DELAY);
        }
        s_requested_wake_sound_url[0] = '\0';
        s_wake_sound_download_retry_after_us = esp_timer_get_time() + kWakeDownloadRetryDelayUs;
        if (s_wake_sound_lock) {
            xSemaphoreGive(s_wake_sound_lock);
        }
        ESP_LOGW(
            TAG,
            "wake sound PSRAM task create failed psram=%u internal=%u largest_internal=%u",
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)
        );
        return false;
    }
    return true;
}

void ensure_selected_wake_sound(const tater_live_settings_t *settings)
{
    if (!settings || !settings->wake_sound_enabled || !settings->wake_sound_url[0]) {
        return;
    }

    char requested_url[sizeof(s_requested_wake_sound_url)] = {0};
    if (s_wake_sound_lock) {
        xSemaphoreTake(s_wake_sound_lock, portMAX_DELAY);
    }
    std::snprintf(requested_url, sizeof(requested_url), "%s", s_requested_wake_sound_url);
    if (s_wake_sound_lock) {
        xSemaphoreGive(s_wake_sound_lock);
    }
    if (std::strcmp(requested_url, settings->wake_sound_url) == 0) {
        if (!s_wake_sound_download_deferred_for_ota || tater_ota_is_running()) {
            return;
        }
    } else if (cached_wake_sound_matches(settings->wake_sound_url)) {
        if (s_wake_sound_lock) {
            xSemaphoreTake(s_wake_sound_lock, portMAX_DELAY);
        }
        std::snprintf(
            s_requested_wake_sound_url,
            sizeof(s_requested_wake_sound_url),
            "%s",
            settings->wake_sound_url
        );
        s_wake_sound_download_deferred_for_ota = false;
        if (s_wake_sound_lock) {
            xSemaphoreGive(s_wake_sound_lock);
        }
        return;
    }
    (void)start_wake_sound_download(settings->wake_sound_url);
}

esp_err_t play_custom_wake_sound(const char *url)
{
    if (!url || !url[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t *data = nullptr;
    size_t size = 0;
    if (cached_wake_sound_load(url, &data, &size)) {
        esp_err_t err = tater_playback_play_wav_data_owned_local(data, size, "custom_wake_sound");
        if (err != ESP_OK) {
            heap_caps_free(data);
        }
        return err;
    }

    (void)start_wake_sound_download(url);
    return ESP_ERR_NOT_FOUND;
}

struct BoundaryPreroll {
    int16_t *pcm;
    size_t sample_count;
    size_t boundary_sample;
    float score;
#if TATER_BOARD_ATOM_ECHO
    tater_segmented_audio_t segmented;
#endif
};

BoundaryPreroll snapshot_boundary_transport(uint64_t boundary_sample, float score)
{
#if TATER_BOARD_ATOM_ECHO
    // A bundle without boundary inference reaches this handoff immediately.
    // Finish reading the trainer/verifier clip before transferring its blocks
    // to the voice sender, which consumes and frees the same history.
    tater_protocol_wait_wake_audio();
#endif
    BoundaryPreroll result = {};
    uint64_t current_end_sample = capture_audio_end_sample();
    uint64_t post_boundary_samples = current_end_sample > boundary_sample
        ? current_end_sample - boundary_sample
        : 0;
    uint64_t requested_samples = std::max<uint64_t>(
        kBoundaryTransportMinimumSamples,
        post_boundary_samples + kBoundaryTransportPreMarkerSamples
    );
    requested_samples = std::min<uint64_t>(requested_samples, kCaptureBufferSamples);

    uint64_t snapshot_end_sample = 0;
#if TATER_BOARD_ATOM_ECHO
    // Transfer the existing PCM allocation to the network sender. Rotating it
    // in place preserves all buffered command audio without a second 64 KiB
    // allocation. Capture resumes after this voice session has finished.
    xSemaphoreTake(s_capture_ring_lock, portMAX_DELAY);
    if (s_capture_ring && s_capture_ring_count) {
        result.sample_count = std::min<size_t>(requested_samples, s_capture_ring_count);
        size_t start = (s_capture_ring_start + s_capture_ring_count - result.sample_count) % kCaptureBufferSamples;
        result.segmented = s_atom_capture_audio;
        result.segmented.start = start;
        s_atom_capture_audio = {};
        result.pcm = s_capture_ring;
        snapshot_end_sample = s_capture_ring_end_sample;
        s_capture_ring = nullptr;
        s_capture_ring_count = s_capture_ring_start = 0;
        s_atom_capture_suspended = true;
    }
    xSemaphoreGive(s_capture_ring_lock);
#else
    result.pcm = snapshot_capture_audio_tail(
        static_cast<size_t>(requested_samples),
        &result.sample_count,
        &snapshot_end_sample
    );
#endif
    if (!result.pcm || result.sample_count == 0) {
        result = {};
        return result;
    }

    uint64_t snapshot_start_sample = snapshot_end_sample >= result.sample_count
        ? snapshot_end_sample - result.sample_count
        : 0;
    if (boundary_sample < snapshot_start_sample) {
        ESP_LOGW(
            TAG,
            "wake boundary fell before transport snapshot boundary=%llu start=%llu",
            (unsigned long long)boundary_sample,
            (unsigned long long)snapshot_start_sample
        );
        boundary_sample = snapshot_start_sample;
    } else if (boundary_sample > snapshot_end_sample) {
        boundary_sample = snapshot_end_sample;
    }
    result.boundary_sample = static_cast<size_t>(boundary_sample - snapshot_start_sample);
    result.score = score;
    return result;
}

BoundaryPreroll estimate_wake_boundary()
{
    BoundaryPreroll result = {};
#if TATER_BOARD_ATOM_ECHO
    if (!s_atom_boundary_validated) return result;
    // Restore wake after failed estimates. A successful handoff leaves its
    // arena available to the voice turn and reloads wake when idle again.
    struct SharedArenaSession {
        SharedArenaSession() {
            s_ready = false;
            destroy_wake_interpreter();
            if (std::strcmp(s_active_model_source, "url") == 0) {
                (void)configure_boundary_model_bytes(s_active_custom_boundary_data, s_active_custom_boundary_size,
                    s_boundary_threshold, s_boundary_search_before_ms, s_boundary_search_after_ms,
                    s_boundary_endpoint_offset_ms);
            } else {
                (void)configure_embedded_boundary();
            }
        }
        ~SharedArenaSession() {
            destroy_boundary_interpreter();
            s_boundary_arena = nullptr;
            if (!s_atom_capture_suspended.load()) {
                restore_atom_active_wake();
            }
        }
    } shared_session;
#endif
    if (!s_boundary_ready || !s_boundary_interpreter || !s_boundary_frontend_ready || s_last_detection_sample == 0) {
        return result;
    }

    int64_t estimate_started_us = esp_timer_get_time();
    int replay_ms = std::max(
        kBoundaryMinimumReplayMs,
        s_boundary_search_before_ms + s_boundary_search_after_ms + kBoundaryReplayWarmupMs
    );
    replay_ms = std::min(replay_ms, static_cast<int>((kCaptureBufferSamples * 1000) / kAudioSampleRate));
    size_t captured_samples = 0;
    uint64_t audio_end_sample = 0;
#if TATER_BOARD_ATOM_ECHO
    int16_t *captured = nullptr;
    int16_t replay_chunk[320];
    xSemaphoreTake(s_capture_ring_lock, portMAX_DELAY);
    captured_samples = std::min<size_t>(replay_ms * (kAudioSampleRate / 1000), s_capture_ring_count);
    audio_end_sample = s_capture_ring_end_sample;
    xSemaphoreGive(s_capture_ring_lock);
#else
    int16_t *captured = snapshot_capture_audio_tail(
        static_cast<size_t>((static_cast<int64_t>(replay_ms) * kAudioSampleRate) / 1000),
        &captured_samples,
        &audio_end_sample
    );
#endif
    if ((!TATER_BOARD_ATOM_ECHO && !captured) || captured_samples == 0) {
        s_boundary_failures++;
        return result;
    }

    FrontendState *boundary_frontend = TATER_BOARD_ATOM_ECHO ? &s_frontend_state : &s_boundary_frontend_state;
    FrontendReset(boundary_frontend);
    if (s_boundary_interpreter->Reset() != kTfLiteOk) {
        ESP_LOGW(TAG, "wake boundary interpreter reset failed");
        heap_caps_free(captured);
        s_boundary_failures++;
        return result;
    }

    int8_t feature_history[kWakeInputElements] = {0};
    size_t feature_frames = 0;
    size_t score_count = 0;
    tater_wake_boundary_policy_t selection = {};
    uint64_t audio_start_sample = audio_end_sample >= captured_samples
        ? audio_end_sample - captured_samples
        : 0;
    uint64_t window_start = s_last_detection_sample > (uint64_t)(s_boundary_search_before_ms * 16)
        ? s_last_detection_sample - (uint64_t)(s_boundary_search_before_ms * 16)
        : 0;
    uint64_t window_end = s_last_detection_sample + (uint64_t)(s_boundary_search_after_ms * 16);

    size_t offset = 0;
    while (offset < captured_samples) {
#if TATER_BOARD_ATOM_ECHO
        if (s_atom_verification_needed.load() && s_atom_verification_done.load()
                && !s_atom_verification_accepted.load()) return result;
#endif
        size_t processed_samples = 0;
        const int16_t *replay_data;
        size_t replay_count = captured_samples - offset;
#if TATER_BOARD_ATOM_ECHO
        replay_count = std::min<size_t>(replay_count, sizeof(replay_chunk) / sizeof(replay_chunk[0]));
        xSemaphoreTake(s_capture_ring_lock, portMAX_DELAY);
        uint64_t oldest = s_capture_ring_end_sample - s_capture_ring_count;
        uint64_t wanted = audio_start_sample + offset;
        bool available = s_capture_ring && wanted >= oldest && wanted + replay_count <= s_capture_ring_end_sample;
        if (available) {
            for (size_t i = 0; i < replay_count; i++) {
                replay_chunk[i] = capture_ring_sample((s_capture_ring_start + (size_t)(wanted - oldest) + i) % kCaptureBufferSamples);
            }
        }
        xSemaphoreGive(s_capture_ring_lock);
        if (!available) {
            ESP_LOGW(TAG, "boundary replay exceeded the PCM ring; using detection marker");
            s_boundary_failures++;
            return result;
        }
        replay_data = replay_chunk;
#else
        replay_data = captured + offset;
#endif
        FrontendOutput frontend_output = FrontendProcessSamples(
            boundary_frontend,
            replay_data,
            replay_count,
            &processed_samples
        );
        if (processed_samples == 0 && frontend_output.size == 0) {
            break;
        }
        offset += processed_samples;
        if (frontend_output.size == 0 || !frontend_output.values || frontend_output.size != kFeatureSize) {
            continue;
        }
        size_t slot = feature_frames % kWakeInputFeatureFrames;
        for (int i = 0; i < kFeatureSize; i++) {
            int32_t value = ((frontend_output.values[i] * kFrontendValueScale) + (kFrontendValueDiv / 2)) / kFrontendValueDiv;
            value += INT8_MIN;
            value = std::min<int32_t>(std::max<int32_t>(value, INT8_MIN), INT8_MAX);
            feature_history[(slot * kFeatureSize) + i] = static_cast<int8_t>(value);
        }
        feature_frames++;
        if ((feature_frames % kWakeInputFeatureFrames) != 0) {
            continue;
        }

        TfLiteTensor *input = s_boundary_interpreter->input(0);
        TfLiteTensor *output = s_boundary_interpreter->output(0);
        std::memcpy(input->data.int8, feature_history, kWakeInputElements);
        if (s_boundary_interpreter->Invoke() != kTfLiteOk) {
            ESP_LOGW(TAG, "wake boundary invoke failed");
            heap_caps_free(captured);
            s_boundary_failures++;
            return result;
        }
        float score = static_cast<float>(output->data.uint8[0]) / 255.0f;
        uint64_t score_sample = audio_start_sample
            + (uint64_t)((kFeatureDurationMs + (kWakeInputFeatureFrames - 1) * kFeatureStepMs) * 16)
            + (uint64_t)(score_count * kWakeInputFeatureFrames * kFeatureStepMs * 16);
        score_count++;
        tater_wake_boundary_note(
            &selection, score_sample, score, s_boundary_threshold,
            window_start, window_end
        );
#if TATER_BOARD_ATOM_ECHO
        vTaskDelay(1);
#endif
    }

    const uint64_t best_sample = selection.endpoint_sample;
    const float best_score = selection.peak_score;
    if (best_sample == 0) {
        ESP_LOGW(TAG, "wake boundary produced no threshold-valid endpoint");
        heap_caps_free(captured);
        s_boundary_failures++;
        return result;
    }
    int64_t adjusted = static_cast<int64_t>(best_sample)
        + static_cast<int64_t>(s_boundary_endpoint_offset_ms * 16)
        - static_cast<int64_t>(kBoundaryCommandGuardMs * 16);
    if (adjusted < static_cast<int64_t>(audio_start_sample)) {
        adjusted = static_cast<int64_t>(audio_start_sample);
    } else if (adjusted > static_cast<int64_t>(audio_end_sample)) {
        adjusted = static_cast<int64_t>(audio_end_sample);
    }
    uint64_t boundary_sample = static_cast<uint64_t>(adjusted);
    heap_caps_free(captured);
    result = snapshot_boundary_transport(boundary_sample, best_score);
    if (!result.pcm || result.sample_count == 0) {
        s_boundary_failures++;
        return result;
    }
    s_last_boundary_score = best_score;
    s_last_boundary_offset_ms = static_cast<int32_t>(
        (static_cast<int64_t>(boundary_sample) - static_cast<int64_t>(s_last_detection_sample)) / 16
    );
    s_boundary_estimates++;
    int64_t elapsed_ms = (esp_timer_get_time() - estimate_started_us) / 1000;
    ESP_LOGI(
        TAG,
        "wake boundary estimated score=%.3f offset_ms=%ld guard_ms=%d preroll=%u boundary=%u post_boundary=%u replay_ms=%d elapsed_ms=%ld peak_offset_ms=%lld",
        (double)best_score,
        (long)s_last_boundary_offset_ms,
        kBoundaryCommandGuardMs,
        (unsigned)result.sample_count,
        (unsigned)result.boundary_sample,
        (unsigned)(result.sample_count - result.boundary_sample),
        replay_ms,
        (long)elapsed_ms,
        (long long)((static_cast<int64_t>(selection.peak_sample)
            - static_cast<int64_t>(s_last_detection_sample)) / 16)
    );
    return result;
}

void play_wake_acknowledgement()
{
    const tater_live_settings_t *settings = tater_live_settings_get();
    bool barge_in = settings && settings->barge_in_enabled && tater_playback_is_playing();
    if (barge_in) {
        ESP_LOGI(TAG, "barge-in stopping playback before voice start");
        tater_protocol_send_log("info", "barge-in stopped playback");
        tater_playback_stop();
    }
    const tater_wake_sound_asset_t *wake_sound = settings && settings->wake_sound_enabled
        ? tater_wake_sound_asset_lookup(settings->wake_sound)
        : nullptr;
    if (wake_sound && !barge_in) {
        esp_err_t sound_err = tater_playback_play_wav_data_local(
            wake_sound->data,
            (size_t)(wake_sound->end - wake_sound->data),
            wake_sound->id);
        if (sound_err != ESP_OK) {
            ESP_LOGW(TAG, "wake sound start failed: %s", esp_err_to_name(sound_err));
            tater_protocol_send_log("warn", "wake sound start failed");
        }
    } else if (!barge_in && settings && settings->wake_sound_enabled && settings->wake_sound_url[0]) {
        esp_err_t sound_err = play_custom_wake_sound(settings->wake_sound_url);
        if (sound_err == ESP_ERR_NOT_FOUND) {
            ESP_LOGI(
                TAG,
                "wake sound caching for future wake id=%s url=%s",
                settings->wake_sound,
                settings->wake_sound_url
            );
            tater_protocol_send_log("info", "wake sound caching");
        } else if (sound_err != ESP_OK) {
            ESP_LOGW(
                TAG,
                "wake sound start failed id=%s: %s",
                settings->wake_sound,
                esp_err_to_name(sound_err)
            );
            tater_protocol_send_log("warn", "wake sound start failed");
        }
    } else if (!barge_in && settings && settings->wake_sound_enabled &&
               std::strcmp(settings->wake_sound, "no_sound") != 0) {
        ESP_LOGW(TAG, "wake sound asset not found: %s", settings->wake_sound);
        tater_protocol_send_log("warn", "wake sound asset not found");
    }
}

void boundary_session_task(void *arg)
{
#if TATER_BOARD_ATOM_ECHO
    (void)arg;
    for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    auto *request = static_cast<BoundarySessionRequest *>(s_atom_boundary_request);
    s_atom_boundary_request = nullptr;
#else
    BoundarySessionRequest *request = static_cast<BoundarySessionRequest *>(arg);
#endif
    char wake_word[32] = "";
    bool task_with_caps = false;
    if (request) {
        std::snprintf(wake_word, sizeof(wake_word), "%s", request->wake_word);
        task_with_caps = request->task_with_caps;
        heap_caps_free(request);
    }

    play_wake_acknowledgement();
    BoundaryPreroll boundary = estimate_wake_boundary();
#if TATER_BOARD_ATOM_ECHO
    bool allowed = true;
    if (s_atom_verification_needed.exchange(false)) {
        while (!s_atom_verification_done.load()) {
            poll_wake_verification_timeout();
            vTaskDelay(pdMS_TO_TICKS(5));
        }
        allowed = s_atom_verification_accepted.load();
    }
    if (!allowed || tater_protocol_voice_active()) {
        for (auto *block : boundary.segmented.blocks) heap_caps_free(block);
        s_atom_playback_hold.store(true);
        suspend_atom_wake_inference();
        if (s_capture_ring_lock) xSemaphoreTake(s_capture_ring_lock, portMAX_DELAY);
        free_atom_capture_audio();
        s_atom_capture_suspended.store(true);
        if (s_capture_ring_lock) xSemaphoreGive(s_capture_ring_lock);
        tater_wake_engine_finish_playback();
        s_boundary_reset_pending.store(true);
        s_boundary_session_running.store(false);
        continue;
    }
#endif
    if (!boundary.pcm || boundary.sample_count == 0 || boundary.boundary_sample > boundary.sample_count) {
        if (boundary.pcm) {
#if TATER_BOARD_ATOM_ECHO
            for (auto *block : boundary.segmented.blocks) heap_caps_free(block);
#else
            heap_caps_free(boundary.pcm);
#endif
        }
#if TATER_BOARD_ATOM_ECHO
        if (s_atom_boundary_validated)
#else
        if (s_boundary_ready)
#endif
        ESP_LOGW(TAG, "wake boundary unavailable; preserving buffered speech with detection marker");
        uint64_t fallback_boundary = s_last_detection_sample > (uint64_t)(kBoundaryCommandGuardMs * 16)
            ? s_last_detection_sample - (uint64_t)(kBoundaryCommandGuardMs * 16)
            : 0;
        boundary = snapshot_boundary_transport(fallback_boundary, 0.0f);
    }
    if (boundary.pcm && boundary.sample_count > 0 && boundary.boundary_sample <= boundary.sample_count) {
#if TATER_BOARD_ATOM_ECHO
        tater_protocol_start_voice_with_segmented_boundary_owned(
#else
        tater_protocol_start_voice_with_wake_boundary(
#endif
            wake_word,
            "micro_wake_word",
#if TATER_BOARD_ATOM_ECHO
            &boundary.segmented,
#else
            boundary.pcm,
#endif
            boundary.sample_count,
            boundary.boundary_sample
        );
#if !TATER_BOARD_ATOM_ECHO
        heap_caps_free(boundary.pcm);
#endif
    } else {
        tater_protocol_start_voice(wake_word, "micro_wake_word");
    }

    s_boundary_reset_pending.store(true, std::memory_order_release);
    s_boundary_session_running.store(false, std::memory_order_release);
#if TATER_BOARD_ATOM_ECHO
    (void)task_with_caps;
    }
#else
    tater_task_delete_current(task_with_caps);
#endif
}

BaseType_t create_boundary_session_task(BoundarySessionRequest *request)
{
    if (!request) {
        return pdFAIL;
    }
#if TATER_BOARD_ATOM_ECHO
    if (!s_atom_boundary_task) return pdFAIL;
    s_atom_boundary_request = request;
    xTaskNotifyGive(s_atom_boundary_task);
    return pdPASS;
#else
#if (configSUPPORT_STATIC_ALLOCATION == 1)
    request->task_with_caps = true;
    BaseType_t created = xTaskCreatePinnedToCoreWithCaps(
        boundary_session_task,
        "wake_boundary",
        8192,
        request,
        5,
        nullptr,
        0,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );
    if (created == pdPASS) {
        return created;
    }
#endif
    request->task_with_caps = false;
    return xTaskCreatePinnedToCore(
        boundary_session_task,
        "wake_boundary",
        8192,
        request,
        5,
        nullptr,
        0
    );
#endif
}

void start_wake_session(const char *wake_word)
{
    bool expected = false;
    if (!s_boundary_session_running.compare_exchange_strong(
            expected,
            true,
            std::memory_order_acq_rel,
            std::memory_order_acquire)) {
        ESP_LOGW(TAG, "wake session already starting; duplicate ignored");
        return;
    }

    BoundarySessionRequest *request = static_cast<BoundarySessionRequest *>(
        heap_caps_calloc(1, sizeof(BoundarySessionRequest), MALLOC_CAP_8BIT)
    );
    if (!request) {
        ESP_LOGW(TAG, "wake boundary request alloc failed; using legacy start");
        tater_protocol_start_voice(wake_word, "micro_wake_word");
        s_boundary_reset_pending.store(true, std::memory_order_release);
        s_boundary_session_running.store(false, std::memory_order_release);
        return;
    }
    std::snprintf(request->wake_word, sizeof(request->wake_word), "%s", wake_word ? wake_word : "");
    if (create_boundary_session_task(request) != pdPASS) {
        heap_caps_free(request);
        ESP_LOGW(TAG, "wake boundary task create failed; using legacy start");
        tater_protocol_start_voice(wake_word, "micro_wake_word");
        s_boundary_reset_pending.store(true, std::memory_order_release);
        s_boundary_session_running.store(false, std::memory_order_release);
    }
}

void complete_wake_verification(
    uint32_t request_id,
    bool accepted,
    bool fail_open,
    const char *reason
)
{
    bool enforced = false;
    bool should_start = false;
    char wake_word[32] = "";
    bool handled = false;

    if (s_wake_verifier_lock) {
        xSemaphoreTake(s_wake_verifier_lock, portMAX_DELAY);
    }
    if (
        request_id != 0
        && request_id == s_wake_verifier_last_id
        && request_id != s_wake_verifier_completed_id
    ) {
        handled = true;
        s_wake_verifier_completed_id = request_id;
        s_wake_verifier_count++;
        if (!accepted && !fail_open) {
            s_wake_verifier_rejections++;
        }
        if (fail_open) {
            s_wake_verifier_fail_open++;
        }
        std::snprintf(
            s_wake_verifier_last_reason,
            sizeof(s_wake_verifier_last_reason),
            "%s",
            reason && reason[0] ? reason : (accepted ? "accepted" : "rejected")
        );
        if (s_wake_verifier_pending && request_id == s_wake_verifier_pending_id) {
            enforced = true;
            should_start = accepted || fail_open;
            std::snprintf(
                wake_word,
                sizeof(wake_word),
                "%s",
                s_wake_verifier_pending_word
            );
            s_wake_verifier_pending = false;
            s_wake_verifier_pending_id = 0;
            s_wake_verifier_deadline_us = 0;
            s_wake_verifier_pending_word[0] = '\0';
        }
    }
    if (s_wake_verifier_lock) {
        xSemaphoreGive(s_wake_verifier_lock);
    }

    if (!handled) {
        return;
    }
    ESP_LOGI(
        TAG,
        "wake verifier result request=%lu accepted=%d fail_open=%d enforced=%d reason=%s",
        (unsigned long)request_id,
        accepted,
        fail_open,
        enforced,
        reason ? reason : ""
    );
    if (!enforced) {
        return;
    }
#if TATER_BOARD_ATOM_ECHO
    s_atom_verification_accepted.store(should_start);
    s_atom_verification_done.store(true);
    return;
#endif
    if (should_start) {
        tater_protocol_send_log("info", fail_open ? "wake verifier fail-open" : "wake verifier accepted");
        start_wake_session(wake_word);
    } else {
        tater_protocol_send_log("info", "wake verifier rejected false wake");
        tater_wake_engine_reset();
    }
}

void poll_wake_verification_timeout()
{
    uint32_t expired_id = 0;
    if (s_wake_verifier_lock) {
        xSemaphoreTake(s_wake_verifier_lock, portMAX_DELAY);
    }
    if (
        s_wake_verifier_pending
        && s_wake_verifier_deadline_us > 0
        && esp_timer_get_time() >= s_wake_verifier_deadline_us
    ) {
        expired_id = s_wake_verifier_pending_id;
    }
    if (s_wake_verifier_lock) {
        xSemaphoreGive(s_wake_verifier_lock);
    }
    if (expired_id != 0) {
        // The request-id/completed guards also handle a reply racing this poll.
        complete_wake_verification(expired_id, true, true, "satellite_timeout_fail_open");
    }
}

bool queue_wake_verification(
    const tater_live_settings_t *settings,
    const char *wake_word,
    bool force_enforce,
    [[maybe_unused]] uint64_t end_sample = UINT64_MAX
)
{
#if TATER_BOARD_ATOM_ECHO
    bool verify = settings && (force_enforce || std::strcmp(settings->wake_verifier_mode, "off") != 0);
    char history[128]; format_probability_history(history, sizeof(history));
    return queue_atom_wake_audio(settings, "wake_detected", wake_word, verify,
        verify && (force_enforce || std::strcmp(settings->wake_verifier_mode, "enforce") == 0),
        s_last_score, s_last_average, s_last_probability_threshold, s_last_active_window_count,
        s_last_min_active_windows, s_last_detection_profile, s_last_peak_threshold, s_last_rise_score, history);
#else
    if (settings && settings->wake_audio_streaming && settings->wake_audio_streaming_version == 2) {
        bool verify = force_enforce || std::strcmp(settings->wake_verifier_mode, "off") != 0;
        char history[128]; format_probability_history(history, sizeof(history));
        return queue_native_wake_audio(settings, "wake_detected", wake_word, verify,
            verify && (force_enforce || std::strcmp(settings->wake_verifier_mode, "enforce") == 0),
            s_last_score, s_last_average, s_last_probability_threshold, s_last_active_window_count,
            s_last_min_active_windows, s_last_detection_profile, s_last_peak_threshold, s_last_rise_score, history, end_sample);
    }
    if (!settings || (!force_enforce && std::strcmp(settings->wake_verifier_mode, "off") == 0)) {
        return false;
    }
    bool enforce = force_enforce || std::strcmp(settings->wake_verifier_mode, "enforce") == 0;
    size_t requested_samples = (
        (size_t)kAudioSampleRate * (size_t)settings->wake_verifier_window_ms
    ) / 1000U;
    size_t sample_count = 0;
    int16_t *pcm = snapshot_capture_audio_tail(requested_samples, &sample_count, nullptr, end_sample);
    if (!pcm || sample_count == 0) {
        if (pcm) {
            heap_caps_free(pcm);
        }
        ESP_LOGW(TAG, "wake verifier skipped: capture ring not ready");
        return false;
    }

    uint32_t request_id = 0;
    if (s_wake_verifier_lock) {
        xSemaphoreTake(s_wake_verifier_lock, portMAX_DELAY);
    }
    s_wake_verifier_generation++;
    if (s_wake_verifier_generation == 0) {
        s_wake_verifier_generation = 1;
    }
    request_id = s_wake_verifier_generation;
    s_wake_verifier_last_id = request_id;
    s_wake_verifier_completed_id = 0;
    std::snprintf(s_wake_verifier_last_reason, sizeof(s_wake_verifier_last_reason), "%s", "pending");
    if (enforce) {
        s_wake_verifier_pending = true;
        s_wake_verifier_pending_id = request_id;
        s_wake_verifier_deadline_us = 0;
        std::snprintf(
            s_wake_verifier_pending_word,
            sizeof(s_wake_verifier_pending_word),
            "%s",
            wake_word ? wake_word : ""
        );
    }
    if (s_wake_verifier_lock) {
        xSemaphoreGive(s_wake_verifier_lock);
    }

    uint32_t queued_id = tater_protocol_send_wake_verification(
        request_id,
        pcm,
        sample_count,
        enforce
    );
    heap_caps_free(pcm);
    if (queued_id == 0) {
        complete_wake_verification(request_id, true, true, "queue_fail_open");
        return enforce;
    }

    ESP_LOGI(
        TAG,
        "wake verifier queued request=%lu mode=%s samples=%u timeout_ms=%u",
        (unsigned long)request_id,
        force_enforce ? "tv_enforce" : settings->wake_verifier_mode,
        (unsigned)sample_count,
        (unsigned)settings->wake_verifier_timeout_ms
    );
    if (!enforce) {
        return true;
    }

    // The existing application service loop owns the timeout. Do not allocate
    // a task/stack per wake: internal-RAM pressure must not bypass a prompt
    // server rejection just because the timeout worker could not be created.
    if (s_wake_verifier_lock) {
        xSemaphoreTake(s_wake_verifier_lock, portMAX_DELAY);
    }
    if (
        s_wake_verifier_pending
        && s_wake_verifier_pending_id == request_id
        && s_wake_verifier_completed_id != request_id
    ) {
        s_wake_verifier_deadline_us = esp_timer_get_time()
            + (int64_t)settings->wake_verifier_timeout_ms * 1000;
    }
    if (s_wake_verifier_lock) {
        xSemaphoreGive(s_wake_verifier_lock);
    }
    return true;
#endif
}

void set_custom_download_running(bool running, const char *url, uint32_t generation)
{
    if (s_custom_model_lock) {
        xSemaphoreTake(s_custom_model_lock, portMAX_DELAY);
    }
    if (!running && generation != 0 && generation != s_custom_download_generation) {
        if (s_custom_model_lock) {
            xSemaphoreGive(s_custom_model_lock);
        }
        return;
    }
    s_custom_download_running = running;
    std::snprintf(s_downloading_custom_url, sizeof(s_downloading_custom_url), "%s", running && url ? url : "");
    s_custom_download_started_us = running ? esp_timer_get_time() : 0;
    if (s_custom_model_lock) {
        xSemaphoreGive(s_custom_model_lock);
    }
}

void set_custom_download_retry_after(int64_t retry_after_us, uint32_t generation)
{
    if (s_custom_model_lock) {
        xSemaphoreTake(s_custom_model_lock, portMAX_DELAY);
    }
    if (generation == 0 || generation == s_custom_download_generation) {
        s_custom_download_retry_after_us = retry_after_us;
    }
    if (s_custom_model_lock) {
        xSemaphoreGive(s_custom_model_lock);
    }
}

void wake_model_download_task(void *arg);

BaseType_t create_wake_download_task(WakeDownloadRequest *request)
{
    if (!request) {
        return pdFAIL;
    }

#if TATER_BOARD_ATOM_ECHO
    request->task_with_caps = false;
    return xTaskCreatePinnedToCore(wake_model_download_task, "wake_model_dl", 8192,
        request, 4, NULL, 0);
#elif (configSUPPORT_STATIC_ALLOCATION == 1)
    request->task_with_caps = true;
    return xTaskCreatePinnedToCoreWithCaps(
        wake_model_download_task,
        "wake_model_dl",
        8192,
        request,
        4,
        NULL,
        0,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );
#else
    request->task_with_caps = false;
    return pdFAIL;
#endif
}

void queue_pending_custom_model(DownloadedWakeModel *model)
{
    if (!model || !model->data || model->size == 0) {
        return;
    }
    if (s_custom_model_lock) {
        xSemaphoreTake(s_custom_model_lock, portMAX_DELAY);
    }
    if (s_pending_custom_model.data) {
        free_custom_model_bytes(s_pending_custom_model.data);
    }
    if (s_pending_custom_model.boundary_data) {
        free_custom_model_bytes(s_pending_custom_model.boundary_data);
    }
#if defined(TATER_ROOM_VERIFIER_ENABLED)
    heap_caps_free(s_pending_custom_model.verifier_profile);
#endif
    s_pending_custom_model = *model;
#if defined(TATER_ROOM_VERIFIER_ENABLED)
    model->verifier_profile = nullptr;
#endif
    model->data = nullptr;
    model->size = 0;
    model->boundary_data = nullptr;
    model->boundary_size = 0;
    if (s_custom_model_lock) {
        xSemaphoreGive(s_custom_model_lock);
    }
}

void wake_model_download_task(void *arg)
{
    WakeDownloadRequest *request = static_cast<WakeDownloadRequest *>(arg);
    char requested_url[sizeof(request->url)] = {0};
    uint32_t request_generation = 0;
    bool task_with_caps = false;
    if (request) {
        std::snprintf(requested_url, sizeof(requested_url), "%s", request->url);
        request_generation = request->generation;
        task_with_caps = request->task_with_caps;
        heap_caps_free(request);
    }

    DownloadedWakeModel model = {};
    uint8_t *json_data = nullptr;
    size_t json_size = 0;
    size_t downloaded_size = 0;
#if defined(TATER_ROOM_VERIFIER_ENABLED)
    uint8_t *profile_data = nullptr;
#endif
    bool ok = false;
    bool deferred_for_ota = false;

    ESP_LOGI(TAG, "wake model custom download starting url=%s", requested_url);
    tater_protocol_send_log("info", "wake model download starting");

    if (ends_with(requested_url, ".tflite")) {
        id_from_url(requested_url, model.id, sizeof(model.id));
        std::snprintf(model.label, sizeof(model.label), "%s", model.id);
        std::snprintf(model.source_url, sizeof(model.source_url), "%s", requested_url);
        std::snprintf(model.model_url, sizeof(model.model_url), "%s", requested_url);
    } else if (http_download_to_memory(
        requested_url,
        kWakeManifestMaxBytes,
        true,
        &json_data,
        &json_size,
        &deferred_for_ota
    )) {
        ok = parse_wake_model_json(requested_url, json_data, json_size, &model);
        heap_caps_free(json_data);
        json_data = nullptr;
        if (!ok) {
            goto done;
        }
    } else {
        goto done;
    }

#if TATER_BOARD_ATOM_ECHO
    if (model.expected_model_size > TATER_ATOM_MODEL_SLOT_BYTES
            || model.expected_boundary_size > TATER_ATOM_MODEL_SLOT_BYTES) {
        set_last_error("wake model exceeds Atom flash cache slot");
        goto done;
    }
    ok = tater_atom_model_store_begin() == ESP_OK
        && tater_atom_model_store_download(0, model.model_url, model.expected_model_size,
            model.model_sha256, &model.size) == ESP_OK;
    if (ok && model.has_boundary) {
        ok = tater_atom_model_store_download(1, model.boundary_model_url, model.expected_boundary_size,
            model.boundary_sha256, &model.boundary_size) == ESP_OK;
    }
    if (ok) ok = tater_atom_model_store_map(model.size, model.boundary_size, &model.data, &model.boundary_data) == ESP_OK;
#else
    ok = http_download_to_memory(
        model.model_url,
        kWakeDownloadedModelMaxBytes,
        false,
        &model.data,
        &model.size,
        &deferred_for_ota
    );
#endif
    if (!ok) {
        goto done;
    }
    if (!tater_background_download_allowed(tater_ota_is_running())) {
        deferred_for_ota = true;
        ok = false;
        goto done;
    }
    if (!tflite::GetModel(model.data) || tflite::GetModel(model.data)->version() != TFLITE_SCHEMA_VERSION) {
        set_last_error("downloaded wake schema mismatch");
        ESP_LOGE(TAG, "downloaded wake model schema mismatch url=%s bytes=%u", model.model_url, (unsigned)model.size);
        ok = false;
        goto done;
    }
    if ((model.expected_model_size > 0 && model.size != model.expected_model_size)
            || !sha256_matches(model.data, model.size, model.model_sha256)) {
        set_last_error("downloaded wake integrity mismatch");
        ESP_LOGE(TAG, "downloaded wake model size or SHA-256 mismatch url=%s", model.model_url);
        ok = false;
        goto done;
    }
    if (model.has_boundary) {
#if !TATER_BOARD_ATOM_ECHO
        ok = http_download_to_memory(
            model.boundary_model_url,
            kWakeDownloadedModelMaxBytes,
            false,
            &model.boundary_data,
            &model.boundary_size,
            &deferred_for_ota
        );
        if (!ok) {
            goto done;
        }
#endif
        if (!tflite::GetModel(model.boundary_data)
                || tflite::GetModel(model.boundary_data)->version() != TFLITE_SCHEMA_VERSION
                || model.boundary_size != model.expected_boundary_size
                || !sha256_matches(model.boundary_data, model.boundary_size, model.boundary_sha256)) {
            set_last_error("downloaded wake boundary integrity mismatch");
            ESP_LOGE(TAG, "downloaded wake boundary size, SHA-256, or schema mismatch url=%s", model.boundary_model_url);
            ok = false;
            goto done;
        }
    }
#if defined(TATER_ROOM_VERIFIER_ENABLED)
    if (model.verifier_size) {
        size_t profile_size = 0;
        if (http_download_to_memory(model.verifier_url, tater_verifier::kMaxProfileBytes + 1,
                false, &profile_data, &profile_size, &deferred_for_ota)) {
            model.verifier_profile = load_room_profile(profile_data, profile_size, model);
        }
        if (deferred_for_ota) {
            ok = false;
            goto done;
        }
        if (!model.verifier_profile) {
            ESP_LOGW(TAG, "wake model activating without the requested verifier");
        }
    }
#endif
    downloaded_size = model.size + model.boundary_size;
    (void)save_cached_custom_wake_model(&model
#if defined(TATER_ROOM_VERIFIER_ENABLED)
        , profile_data
#endif
    );
    queue_pending_custom_model(&model);
    set_last_error("wake model download ready");
    s_custom_download_deferred_for_ota = false;
    ESP_LOGI(TAG, "wake model custom download ready id=%s source=%s model=%s bytes=%u", model.id, model.source_url, model.model_url, (unsigned)downloaded_size);
    tater_protocol_send_log("info", "wake model download ready");

done:
    if (deferred_for_ota) {
        s_custom_download_deferred_for_ota = true;
        set_custom_download_retry_after(0, request_generation);
        set_last_error("wake model download deferred during OTA");
        ESP_LOGI(TAG, "wake model download deferred during OTA url=%s", requested_url);
        tater_protocol_send_log("info", "wake model download deferred during OTA");
    } else if (!ok) {
        s_custom_download_failures++;
        set_custom_download_retry_after(esp_timer_get_time() + kWakeDownloadRetryDelayUs, request_generation);
        char message[192];
        std::snprintf(
            message,
            sizeof(message),
            "wake model download failed psram=%u internal=%u largest_internal=%u",
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)
        );
        ESP_LOGE(TAG, "%s url=%s", message, requested_url);
        tater_protocol_send_log("error", message);
    } else {
        set_custom_download_retry_after(0, request_generation);
    }
    if (json_data) {
        heap_caps_free(json_data);
    }
    if (model.data) {
        free_custom_model_bytes(model.data);
    }
    if (model.boundary_data) {
        free_custom_model_bytes(model.boundary_data);
    }
#if defined(TATER_ROOM_VERIFIER_ENABLED)
    heap_caps_free(profile_data);
    heap_caps_free(model.verifier_profile);
#endif
    set_custom_download_running(false, "", request_generation);
#if TATER_BOARD_ATOM_ECHO
    tater_wake_engine_finish_playback();
    ESP_LOGI(TAG, "Atom remote wake download complete ok=%d stack_margin=%u", ok,
        (unsigned)uxTaskGetStackHighWaterMark(NULL));
#endif
    tater_task_delete_current(task_with_caps);
}

void consume_pending_custom_model(const tater_live_settings_t *settings)
{
    DownloadedWakeModelPtr pending;
    if (s_custom_model_lock) {
        xSemaphoreTake(s_custom_model_lock, portMAX_DELAY);
    }
    if (s_pending_custom_model.data) {
        pending = allocate_downloaded_wake_model();
        if (pending) {
            *pending = s_pending_custom_model;
            s_pending_custom_model = {};
        } else {
            set_last_error("custom wake handoff allocation failed");
        }
    }
    if (s_custom_model_lock) {
        xSemaphoreGive(s_custom_model_lock);
    }
    if (!pending) {
        return;
    }

    const char *selected_url = settings ? settings->wake_word_url : "";
    if (!settings || !is_custom_wake_word(settings->wake_word) || std::strcmp(selected_url, pending->source_url) != 0) {
        ESP_LOGW(TAG, "discarding stale custom wake model url=%s selected=%s", pending->source_url, selected_url ? selected_url : "");
        return;
    }

    (void)configure_downloaded_wake_model(pending.get());
}

bool start_custom_wake_model_download(const char *url, bool force_download)
{
    if (!url || !url[0]) {
        set_last_error("custom wake url missing");
        return false;
    }
    const bool active_url = s_ready && std::strcmp(s_active_model_source, "url") == 0
        && std::strcmp(s_active_model_url, url) == 0;
#if defined(TATER_ROOM_VERIFIER_ENABLED)
    force_download = force_download || (active_url && s_custom_cache_needs_verifier_refresh
        && tater_network_is_connected());
#endif
    if (!force_download && active_url) return true;
    if (!tater_background_download_allowed(tater_ota_is_running())) {
        if (!s_custom_download_deferred_for_ota) {
            ESP_LOGI(TAG, "wake model download queued until OTA completes url=%s", url);
            tater_protocol_send_log("info", "wake model download queued until OTA completes");
        }
        s_custom_download_deferred_for_ota = true;
        set_last_error("wake model download queued until OTA completes");
        return false;
    }
    s_custom_download_deferred_for_ota = false;
    bool wake_sound_download_running = false;
    if (s_wake_sound_lock) {
        xSemaphoreTake(s_wake_sound_lock, portMAX_DELAY);
    }
    wake_sound_download_running = s_wake_sound_download_running;
    if (s_wake_sound_lock) {
        xSemaphoreGive(s_wake_sound_lock);
    }
    if (wake_sound_download_running) {
        return false;
    }
    uint32_t request_generation = 0;
    if (s_custom_model_lock) {
        xSemaphoreTake(s_custom_model_lock, portMAX_DELAY);
    }
    bool already_running = s_custom_download_running;
    bool already_requested = std::strcmp(s_requested_custom_url, url) == 0;
    int64_t now_us = esp_timer_get_time();
    bool stale_running = already_running && s_custom_download_started_us > 0 &&
        (now_us - s_custom_download_started_us) > kWakeDownloadStaleUs;
    if (already_requested && already_running && !stale_running) {
        if (s_custom_model_lock) {
            xSemaphoreGive(s_custom_model_lock);
        }
        return s_ready;
    }
    if (already_requested && !already_running && now_us < s_custom_download_retry_after_us) {
        if (s_custom_model_lock) {
            xSemaphoreGive(s_custom_model_lock);
        }
        return s_ready;
    }
    if (s_custom_model_lock) {
        xSemaphoreGive(s_custom_model_lock);
    }

#if TATER_BOARD_ATOM_ECHO
    s_atom_playback_hold.store(true);
    suspend_atom_wake_inference();
    if (s_capture_ring_lock) xSemaphoreTake(s_capture_ring_lock, portMAX_DELAY);
    free_atom_capture_audio();
    if (s_capture_ring_lock) xSemaphoreGive(s_capture_ring_lock);
    s_atom_boundary_validated = false;
#endif
    if (!force_download && load_cached_custom_wake_model(url)) {
#if TATER_BOARD_ATOM_ECHO
        s_atom_playback_hold.store(false);
#endif
        if (s_custom_model_lock) {
            xSemaphoreTake(s_custom_model_lock, portMAX_DELAY);
        }
        std::snprintf(s_requested_custom_url, sizeof(s_requested_custom_url), "%s", url);
        if (s_custom_model_lock) {
            xSemaphoreGive(s_custom_model_lock);
        }
        return true;
    }

    if (s_custom_model_lock) {
        xSemaphoreTake(s_custom_model_lock, portMAX_DELAY);
    }
    if (force_download) {
        ESP_LOGI(TAG, "wake model custom reload requested url=%s", url);
        tater_protocol_send_log("info", "wake model reload requested");
    }
    std::snprintf(s_requested_custom_url, sizeof(s_requested_custom_url), "%s", url);
    s_custom_download_generation++;
    request_generation = s_custom_download_generation;
    s_custom_download_running = true;
    s_custom_download_started_us = esp_timer_get_time();
    s_custom_download_retry_after_us = 0;
    std::snprintf(s_downloading_custom_url, sizeof(s_downloading_custom_url), "%s", url);
    if (s_custom_model_lock) {
        xSemaphoreGive(s_custom_model_lock);
    }

    WakeDownloadRequest *request = static_cast<WakeDownloadRequest *>(heap_caps_calloc(1, sizeof(WakeDownloadRequest), MALLOC_CAP_8BIT));
    if (!request) {
        set_custom_download_running(false, "", request_generation);
        set_custom_download_retry_after(esp_timer_get_time() + kWakeDownloadRetryDelayUs, request_generation);
        set_last_error("custom wake request alloc failed");
#if TATER_BOARD_ATOM_ECHO
        tater_wake_engine_finish_playback();
#endif
        return false;
    }
    std::snprintf(request->url, sizeof(request->url), "%s", url);
    request->generation = request_generation;
    BaseType_t created = create_wake_download_task(request);
    if (created != pdPASS) {
        heap_caps_free(request);
        set_custom_download_running(false, "", request_generation);
        set_custom_download_retry_after(esp_timer_get_time() + kWakeDownloadRetryDelayUs, request_generation);
        set_last_error("custom wake download task failed");
        ESP_LOGE(
            TAG,
            "wake download PSRAM task create failed psram=%u internal=%u largest=%u; retrying in 5 seconds",
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)
        );
#if TATER_BOARD_ATOM_ECHO
        tater_wake_engine_finish_playback();
#endif
        return false;
    }
#if defined(TATER_ROOM_VERIFIER_ENABLED)
    if (active_url) s_custom_cache_needs_verifier_refresh = false;
#endif
    set_last_error("wake model downloading");
    return s_ready;
}

bool ensure_selected_wake_model(const tater_live_settings_t *settings)
{
    const char *wake_word = settings ? settings->wake_word : "hey_tater";
    if (is_custom_wake_word(wake_word)) {
        uint32_t generation = settings ? settings->wake_settings_generation : 0;
        bool force_download = s_observed_wake_settings_generation != 0 &&
            generation != s_observed_wake_settings_generation;
#if TATER_BOARD_ATOM_ECHO
        uint32_t request_generation = s_custom_download_generation;
#endif
        bool ok = start_custom_wake_model_download(settings ? settings->wake_word_url : "", force_download);
        if (ok
#if TATER_BOARD_ATOM_ECHO
                || s_custom_download_generation != request_generation
#endif
                ) {
            // Atom releases its interpreter before downloading. Remember the
            // settings that started this request even while it is not ready,
            // so activating its result does not immediately force a reload.
            s_observed_wake_settings_generation = generation;
        }
#if TATER_BOARD_ATOM_ECHO
        if (!ok && !s_custom_download_running && !s_ready) {
            return configure_wake_model(tater_wake_model_asset_lookup("hey_tater"));
        }
#endif
        return ok;
    }

    const tater_wake_model_asset_t *asset = tater_wake_model_asset_lookup(wake_word);
    if (!asset) {
        if (std::strcmp(s_pending_wake_word, wake_word ? wake_word : "") != 0) {
            std::snprintf(s_pending_wake_word, sizeof(s_pending_wake_word), "%s", wake_word ? wake_word : "");
            set_last_errorf("wake model unavailable: %s", s_pending_wake_word);
            ESP_LOGW(TAG, "wake model unavailable id=%s", s_pending_wake_word);
            tater_protocol_send_log("warn", "wake model unavailable");
        }
        return s_ready;
    }
    if (s_ready && std::strcmp(s_active_model_source, "embedded") == 0 && std::strcmp(asset->id, s_active_wake_word) == 0) {
        return true;
    }
    std::snprintf(s_pending_wake_word, sizeof(s_pending_wake_word), "%s", asset->id);
    return configure_wake_model(asset);
}

bool runtime_enabled()
{
    if (!s_ready) {
        return false;
    }
    if (s_timer_stop_mode_requested || s_timer_stop_mode_active) {
        return s_timer_stop_mode_requested
            && s_timer_stop_mode_active
            && !tater_ota_is_running()
            && tater_protocol_can_detect_timer_stop();
    }
    const tater_live_settings_t *settings = tater_live_settings_get();
    if (!settings || !tater_live_settings_wake_enabled() || std::strcmp(settings->wake_engine, "micro_wake_word") != 0) {
        return false;
    }
    if (esp_timer_get_time() < s_cooldown_until_us) {
        return false;
    }
    if (tater_ota_is_running() || (!s_setup_diagnostics && !tater_protocol_can_start_local_wake())) {
        return false;
    }
    return true;
}

bool debug_logging_enabled(const tater_live_settings_t *settings)
{
    return settings && std::strcmp(settings->logging_level, "debug") == 0;
}

const char *tensor_type_name(TfLiteType type)
{
    switch (type) {
        case kTfLiteFloat32:
            return "float32";
        case kTfLiteInt32:
            return "int32";
        case kTfLiteUInt8:
            return "uint8";
        case kTfLiteInt64:
            return "int64";
        case kTfLiteString:
            return "string";
        case kTfLiteBool:
            return "bool";
        case kTfLiteInt16:
            return "int16";
        case kTfLiteComplex64:
            return "complex64";
        case kTfLiteInt8:
            return "int8";
        case kTfLiteFloat16:
            return "float16";
        case kTfLiteFloat64:
            return "float64";
        case kTfLiteComplex128:
            return "complex128";
        case kTfLiteUInt64:
            return "uint64";
        case kTfLiteResource:
            return "resource";
        case kTfLiteVariant:
            return "variant";
        case kTfLiteUInt32:
            return "uint32";
        case kTfLiteUInt16:
            return "uint16";
        case kTfLiteInt4:
            return "int4";
        default:
            return "unknown";
    }
}

void format_tensor_dims(const TfLiteTensor *tensor, char *buffer, size_t buffer_size)
{
    if (!buffer || buffer_size == 0) {
        return;
    }
    buffer[0] = '\0';
    if (!tensor || !tensor->dims) {
        std::snprintf(buffer, buffer_size, "[]");
        return;
    }
    size_t used = 0;
    used += std::snprintf(buffer + used, buffer_size - used, "[");
    for (int i = 0; i < tensor->dims->size && used < buffer_size; i++) {
        used += std::snprintf(
            buffer + used,
            buffer_size - used,
            "%s%d",
            i == 0 ? "" : ",",
            tensor->dims->data[i]
        );
    }
    if (used < buffer_size) {
        std::snprintf(buffer + used, buffer_size - used, "]");
    } else {
        buffer[buffer_size - 1] = '\0';
    }
}

void log_tensor(const char *label, const TfLiteTensor *tensor)
{
    char dims[64];
    format_tensor_dims(tensor, dims, sizeof(dims));
    if (!tensor) {
        ESP_LOGW(TAG, "%s tensor missing", label);
        return;
    }
    ESP_LOGI(
        TAG,
        "%s tensor type=%s bytes=%u dims=%s scale=%.8f zero_point=%ld",
        label,
        tensor_type_name(tensor->type),
        (unsigned)tensor->bytes,
        dims,
        (double)tensor->params.scale,
        (long)tensor->params.zero_point
    );
}

bool convert_frontend_output(const FrontendOutput &frontend_output, int8_t *feature_out)
{
    if (!feature_out || !frontend_output.values || frontend_output.size != kFeatureSize) {
        ESP_LOGW(TAG, "frontend output mismatch size=%u", (unsigned)frontend_output.size);
        return false;
    }

    int32_t feature_min = INT8_MAX;
    int32_t feature_max = INT8_MIN;
    int32_t feature_sum = 0;
    for (int i = 0; i < kFeatureSize; i++) {
        int32_t value = ((frontend_output.values[i] * kFrontendValueScale) + (kFrontendValueDiv / 2)) / kFrontendValueDiv;
        value += INT8_MIN;
        value = std::min<int32_t>(std::max<int32_t>(value, INT8_MIN), INT8_MAX);
        feature_out[i] = static_cast<int8_t>(value);
        if (value < feature_min) {
            feature_min = value;
        }
        if (value > feature_max) {
            feature_max = value;
        }
        feature_sum += value;
    }
    s_feature_last_min = feature_min;
    s_feature_last_max = feature_max;
    s_feature_last_mean = static_cast<float>(feature_sum) / static_cast<float>(kFeatureSize);
    s_feature_frames++;
    return true;
}

float run_wake_model()
{
    TfLiteTensor *input = s_wake_interpreter ? s_wake_interpreter->input(0) : nullptr;
    TfLiteTensor *output = s_wake_interpreter ? s_wake_interpreter->output(0) : nullptr;
    if (!input || !output || input->type != kTfLiteInt8 || output->type != kTfLiteUInt8) {
        ESP_LOGE(TAG, "wake tensor shape/type mismatch");
        return 0.0f;
    }
    if (input->bytes < kWakeInputElements || output->bytes < 1) {
        ESP_LOGE(TAG, "wake tensor too small input=%u output=%u", (unsigned)input->bytes, (unsigned)output->bytes);
        return 0.0f;
    }

    std::memcpy(input->data.int8, s_feature_history, kWakeInputElements);
    if (s_wake_interpreter->Invoke() != kTfLiteOk) {
        ESP_LOGW(TAG, "wake model invoke failed");
        return 0.0f;
    }

    s_inference_count++;
    uint8_t raw = output->data.uint8[0];
    s_last_raw_score = raw;
    float score = static_cast<float>(raw) / 255.0f;
    if (score < 0.0f) {
        score = 0.0f;
    } else if (score > 1.0f) {
        score = 1.0f;
    }
    return score;
}

bool score_window_triggered(float score)
{
    if (s_timer_stop_mode_active) {
        constexpr size_t stop_window = 5;
        constexpr float stop_threshold = 0.50f;
        std::snprintf(s_last_detection_profile, sizeof(s_last_detection_profile), "%s", "timer_stop");
        s_score_window[s_score_window_index] = score;
        s_score_window_index = (s_score_window_index + 1) % stop_window;
        if (s_score_window_count < stop_window) {
            s_score_window_count++;
        }
        size_t count = score_window_count(stop_window);
        float sum = 0.0f;
        float peak = 0.0f;
        for (size_t i = 0; i < count; i++) {
            float value = score_window_value_at(i, count, stop_window);
            sum += value;
            peak = std::max(peak, value);
        }
        s_last_average = count > 0 ? sum / static_cast<float>(count) : 0.0f;
        s_last_peak = peak;
        s_last_probability_threshold = stop_threshold;
        s_last_peak_threshold = stop_threshold;
        s_last_active_window_count = active_windows_at_or_above(stop_threshold, stop_window);
        s_last_min_active_windows = 1;
        s_last_rise_score = score_window_rise_score(count, stop_window);
        s_last_cooldown_ms = 0;
        s_last_verification_required = false;
        if (count < stop_window) {
            std::snprintf(s_last_reject_reason, sizeof(s_last_reject_reason), "%s", "warming_up");
            return false;
        }
        bool detected = s_last_average >= stop_threshold;
        std::snprintf(
            s_last_reject_reason,
            sizeof(s_last_reject_reason),
            "%s",
            detected ? "" : "average"
        );
        return detected;
    }

    const tater_live_settings_t *settings = tater_live_settings_get();
    uint8_t window = static_cast<uint8_t>(normalized_score_window(settings));
    const char *sensitivity = settings ? settings->wake_sensitivity : "normal";
    const char *environment = settings ? settings->wake_environment : "balanced";
    float cutoff = settings ? settings->wake_threshold : 0.97f;
#if defined(TATER_ROOM_VERIFIER_ENABLED)
    (void)tater_room_verifier::detector_policy(&cutoff, &window);
#endif
    tater_wake_detection_policy_t policy = tater_wake_detection_policy_make(
        sensitivity, environment, cutoff, window);
    float threshold = policy.probability_threshold;
    const char *profile = tater_wake_environment_name(policy.environment);
    std::snprintf(s_last_detection_profile, sizeof(s_last_detection_profile), "%s", profile);

    s_score_window[s_score_window_index] = score;
    s_score_window_index = (s_score_window_index + 1) % window;
    if (s_score_window_count < window) {
        s_score_window_count++;
    }

    size_t count = score_window_count(window);
    float sum = 0.0f;
    float peak = 0.0f;
    for (size_t i = 0; i < count; i++) {
        float value = score_window_value_at(i, count, window);
        sum += value;
        if (value > peak) {
            peak = value;
        }
    }
    s_last_average = count > 0 ? sum / static_cast<float>(count) : 0.0f;
    s_last_peak = peak;
    s_last_probability_threshold = threshold;
    s_last_peak_threshold = policy.peak_threshold;
    s_last_active_window_count = active_windows_at_or_above(threshold, window);
    s_last_min_active_windows = policy.min_active_windows;
    s_last_rise_score = score_window_rise_score(count, window);
    s_last_cooldown_ms = policy.cooldown_ms;
    s_last_verification_required = policy.require_verification;

    if (count < window) {
        std::snprintf(s_last_reject_reason, sizeof(s_last_reject_reason), "%s", "warming_up");
        return false;
    }

    bool average_detected = s_last_average >= threshold;
    bool peak_detected = s_last_peak >= s_last_peak_threshold;
    bool active_windows_detected = s_last_active_window_count >= s_last_min_active_windows;
    bool shape_detected = s_last_rise_score >= policy.minimum_rise_score;
    bool detected = average_detected && peak_detected && active_windows_detected && shape_detected;
    if (detected) {
        s_last_reject_reason[0] = '\0';
    } else if (!average_detected) {
        std::snprintf(s_last_reject_reason, sizeof(s_last_reject_reason), "%s", "average");
    } else if (!peak_detected) {
        std::snprintf(s_last_reject_reason, sizeof(s_last_reject_reason), "%s", "peak");
    } else if (!active_windows_detected) {
        std::snprintf(s_last_reject_reason, sizeof(s_last_reject_reason), "%s", "active_windows");
    } else {
        std::snprintf(s_last_reject_reason, sizeof(s_last_reject_reason), "%s", "score_shape");
    }
    return detected;
}

void dispatch_wake_detection(
    const tater_live_settings_t *settings,
    const char *wake_word,
    [[maybe_unused]] const char *room_block_reason = nullptr,
    uint64_t end_sample = UINT64_MAX
)
{
    const float threshold = s_last_probability_threshold > 0.0f
        ? s_last_probability_threshold
        : (settings ? settings->wake_threshold : 0.97f);
    char probability_history[128];
    format_probability_history(probability_history, sizeof(probability_history));
#if defined(TATER_ROOM_VERIFIER_ENFORCE)
    if (room_block_reason) {
        ESP_LOGI(TAG, "local wake blocked by room verifier: %s", room_block_reason);
        tater_protocol_send_log("info", "local wake blocked by room verifier");
        // Retain trainer collection for detector hits, including those blocked
        // locally. Only accepted hits can reach STT or open a voice session.
        if (settings && settings->wake_audio_streaming && settings->wake_audio_streaming_version == 2) {
            (void)queue_native_wake_audio(settings, "wake_detected", wake_word, false, false,
                s_last_score, s_last_average, threshold, s_last_active_window_count, s_last_min_active_windows,
                s_last_detection_profile, s_last_peak_threshold, s_last_rise_score, probability_history, end_sample);
            return;
        }
    } else
#endif
    {
        ESP_LOGI(
            TAG,
            "wake detected score=%.3f avg=%.3f peak=%.3f threshold=%.3f profile=%s active=%u/%u rise=%.3f",
            (double)s_last_score,
            (double)s_last_average,
            (double)s_last_peak,
            (double)threshold,
            s_last_detection_profile,
            (unsigned)s_last_active_window_count,
            (unsigned)s_last_min_active_windows,
            (double)s_last_rise_score
        );
        tater_protocol_send_log("info", "local wake word detected");
    }
    queue_capture_upload("wake_detected", wake_word, s_last_score, s_last_average, threshold,
        s_last_active_window_count, s_last_min_active_windows, s_last_detection_profile,
        s_last_peak_threshold, s_last_rise_score, probability_history, end_sample);
    if (room_block_reason) {
        return;
    }

    bool verifier_queued = queue_wake_verification(settings, wake_word, s_last_verification_required, end_sample);
    bool verifier_enforced = verifier_queued
        && settings
        && (
            s_last_verification_required
            || std::strcmp(settings->wake_verifier_mode, "enforce") == 0
        );
    if (TATER_BOARD_ATOM_ECHO || !verifier_enforced) {
        start_wake_session(wake_word);
    }
}

#if defined(TATER_ROOM_VERIFIER_ENFORCE)
bool poll_room_verifier(const tater_live_settings_t *settings)
{
    if (!s_room_verifier_deadline_us) {
        return false;
    }
    if (!settings || settings->wake_settings_generation != s_room_verifier_settings_generation
        || !tater_live_settings_wake_enabled() || std::strcmp(settings->wake_engine, "micro_wake_word") != 0
        || s_timer_stop_mode_requested || tater_ota_is_running() || !tater_protocol_can_start_local_wake()) {
        s_room_verifier_deadline_us = 0;
        s_boundary_reset_pending.store(true);
        return true;
    }

    using tater_room_verifier::Result;
    const Result result = tater_room_verifier::result();
    const bool expired = esp_timer_get_time() >= s_room_verifier_deadline_us;
    if (result == Result::Pending && !expired) {
        return true;
    }

    s_room_verifier_deadline_us = 0;
    const char *block_reason = nullptr;
    if (expired) {
        tater_room_verifier::record_timeout();
        ESP_LOGW(TAG, "local wake verifier timed out; continuing wake");
    } else if (result == Result::Reject) {
        block_reason = "score below cutoff";
    }
    dispatch_wake_detection(settings, s_room_verifier_wake_word, block_reason, s_room_verifier_trigger_sample);
    // The check can outlast cooldown. Discard detector history from before
    // that gap before running inference on new frames.
    s_boundary_reset_pending.store(true);
    return true;
}
#endif

void handle_feature_frame(const int8_t *feature, [[maybe_unused]] uint64_t frame_end_sample)
{
    flush_pending_close_miss();

    size_t slot = s_feature_history_frames % kWakeInputFeatureFrames;
    std::memcpy(s_feature_history + (slot * kFeatureSize), feature, kFeatureSize);
    s_feature_history_frames++;
    if ((s_feature_history_frames % kWakeInputFeatureFrames) != 0) {
        return;
    }

    s_last_score = run_wake_model();
    bool triggered = score_window_triggered(s_last_score);
    const tater_live_settings_t *settings = tater_live_settings_get();
    if (s_timer_stop_mode_active) {
        if (triggered) {
            s_detection_count++;
            ESP_LOGI(
                TAG,
                "timer stop detected score=%.3f average=%.3f peak=%.3f",
                (double)s_last_score,
                (double)s_last_average,
                (double)s_last_peak
            );
            tater_protocol_send_log("info", "local timer stop word detected");
            tater_protocol_timer_stop_from_device();
        }
        return;
    }
    if (debug_logging_enabled(settings)) {
        int64_t now_us = esp_timer_get_time();
        float threshold = s_last_probability_threshold > 0.0f
            ? s_last_probability_threshold
            : (settings ? settings->wake_threshold : 0.97f);
        if ((now_us - s_last_debug_log_us) >= 500000 || s_last_score >= (threshold * 0.5f)) {
            ESP_LOGI(
                TAG,
                "wake score raw=%ld score=%.3f avg=%.3f peak=%.3f threshold=%.3f peak_threshold=%.3f profile=%s active=%u/%u rise=%.3f reject=%s rms=%.1f mean=%.1f audio_peak=%ld feature_min=%ld feature_max=%ld feature_mean=%.1f chunks=%lu",
                (long)s_last_raw_score,
                (double)s_last_score,
                (double)s_last_average,
                (double)s_last_peak,
                (double)threshold,
                (double)s_last_peak_threshold,
                s_last_detection_profile,
                (unsigned)s_last_active_window_count,
                (unsigned)s_last_min_active_windows,
                (double)s_last_rise_score,
                s_last_reject_reason[0] ? s_last_reject_reason : "-",
                (double)s_audio_last_rms,
                (double)s_audio_last_abs_mean,
                (long)s_audio_last_peak,
                (long)s_feature_last_min,
                (long)s_feature_last_max,
                (double)s_feature_last_mean,
                (unsigned long)s_audio_chunks_seen
            );
            s_last_debug_log_us = now_us;
        }
    }
    if (!triggered) {
        const char *wake_word = active_detection_wake_word(settings);
        float threshold = s_last_probability_threshold > 0.0f
            ? s_last_probability_threshold
            : (settings ? settings->wake_threshold : 0.97f);
        char probability_history[128];
        format_probability_history(probability_history, sizeof(probability_history));
        maybe_queue_close_miss(
            settings,
            wake_word,
            s_last_score,
            s_last_average,
            threshold,
            active_windows_at_or_above(settings ? settings->close_miss_threshold : 0.78f, normalized_score_window(settings)),
            s_last_min_active_windows,
            s_last_detection_profile,
            s_last_peak_threshold,
            s_last_rise_score,
            probability_history
        );
        return;
    }

    const char *wake_word = active_detection_wake_word(settings);
    clear_pending_close_miss();
    s_detection_count++;
    const int64_t trigger_time_us = esp_timer_get_time();
    s_cooldown_until_us = trigger_time_us + ((int64_t)s_last_cooldown_ms * 1000);
    s_last_detection_sample = s_audio_samples_seen;
#if defined(TATER_ROOM_VERIFIER_ENABLED)
    const auto result = tater_room_verifier::check(frame_end_sample);
#if defined(TATER_ROOM_VERIFIER_ENFORCE)
    if (result == tater_room_verifier::Result::Pending) {
        // Keep capturing microphone PCM while the worker scores the trigger.
        s_room_verifier_trigger_sample = frame_end_sample;
        std::snprintf(s_room_verifier_wake_word, sizeof(s_room_verifier_wake_word), "%s", wake_word);
        s_room_verifier_settings_generation = settings ? settings->wake_settings_generation : 0;
        s_room_verifier_deadline_us = trigger_time_us + kRoomVerifierTimeoutUs;
        return;
    }
#else
    (void)result;
#endif
    dispatch_wake_detection(settings, wake_word, nullptr, frame_end_sample);
#else
    dispatch_wake_detection(settings, wake_word);
#endif
}

void process_audio_frontend(const int16_t *pcm, size_t sample_count)
{
    size_t offset = 0;
    while (offset < sample_count) {
        size_t processed_samples = 0;
        FrontendOutput frontend_output = FrontendProcessSamples(
            &s_frontend_state,
            pcm + offset,
            sample_count - offset,
            &processed_samples
        );
        if (processed_samples == 0 && frontend_output.size == 0) {
            break;
        }
        offset += processed_samples;

        if (frontend_output.size == 0) {
            continue;
        }
        int8_t feature[kFeatureSize] = {0};
        if (convert_frontend_output(frontend_output, feature)) {
            // The capture ring already holds the full block. Use the samples
            // consumed by this frame to exclude audio after the trigger.
            const size_t unread_samples = sample_count - offset;
            const uint64_t frame_end_sample = s_audio_samples_seen >= unread_samples
                ? s_audio_samples_seen - unread_samples : 0;
            handle_feature_frame(feature, frame_end_sample);
#if defined(TATER_ROOM_VERIFIER_ENFORCE)
            if (s_room_verifier_deadline_us) {
                break;
            }
#endif
            if (s_boundary_session_running.load(std::memory_order_acquire)) {
                break;
            }
        }
    }
}

}  // namespace

extern "C" bool tater_wake_engine_read_capture_samples(uint64_t first, int16_t *output, size_t count)
{
#if TATER_BOARD_ATOM_ECHO || defined(TATER_ROOM_VERIFIER_ENABLED)
    if (!output || !count || !s_capture_ring_lock) return false;
    xSemaphoreTake(s_capture_ring_lock, portMAX_DELAY);
    uint64_t oldest = s_capture_ring_end_sample - s_capture_ring_count;
    bool available = s_capture_ring && first >= oldest && first <= s_capture_ring_end_sample
        && count <= s_capture_ring_end_sample - first;
    if (available) for (size_t i = 0; i < count; ++i)
        output[i] = capture_ring_sample((s_capture_ring_start + (size_t)(first - oldest) + i) % kCaptureBufferSamples);
    xSemaphoreGive(s_capture_ring_lock);
    return available;
#else
    (void)first; (void)output; (void)count;
    return false;
#endif
}

extern "C" void tater_wake_engine_capture_result(uint32_t id, bool ok, const char *reason)
{
#if TATER_BOARD_ATOM_ECHO
    if (!id || !s_atom_capture_pending_id.compare_exchange_strong(id, 0)) return;
    s_capture_upload_running.store(false);
    if (ok) ++s_capture_upload_count; else ++s_capture_upload_failures;
    set_capture_last_error(ok ? "" : reason);
    ESP_LOGI(TAG, "trainer relay result ok=%d reason=%s", ok, reason ? reason : "");
#else
    if (!id || !s_native_capture_pending_id.compare_exchange_strong(id, 0)) return;
    s_capture_upload_running.store(false);
    if (ok) {
        ++s_capture_upload_count;
        std::snprintf(s_capture_last_event_type, sizeof(s_capture_last_event_type), "%s", s_native_capture_event);
    } else ++s_capture_upload_failures;
    set_capture_last_error(ok ? "" : reason);
#endif
}

extern "C" void tater_wake_engine_capture_cancelled(uint32_t id)
{
#if !TATER_BOARD_ATOM_ECHO
    if (!id || !s_native_capture_pending_id.compare_exchange_strong(id, 0)) return;
    s_capture_upload_running.store(false);
    ++s_capture_upload_skipped;
    set_capture_last_error("");
#else
    (void)id;
#endif
}

extern "C" bool tater_wake_engine_capture_idle(void)
{
    return capture_upload_may_run();
}

extern "C" void tater_wake_engine_wake_audio_sent(uint32_t id, bool ok)
{
    if (!ok) {
        tater_wake_engine_capture_result(id, false, "audio window unavailable or stream failed");
        complete_wake_verification(id, true, true, "stream_fail_open");
        return;
    }
    if (s_wake_verifier_lock) xSemaphoreTake(s_wake_verifier_lock, portMAX_DELAY);
    if (s_wake_verifier_pending && s_wake_verifier_pending_id == id && s_wake_verifier_completed_id != id)
        s_wake_verifier_deadline_us = esp_timer_get_time() + tater_live_settings_get()->wake_verifier_timeout_ms * 1000LL;
    if (s_wake_verifier_lock) xSemaphoreGive(s_wake_verifier_lock);
}

extern "C" esp_err_t tater_wake_engine_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }
    if (!s_custom_model_lock) {
        s_custom_model_lock = xSemaphoreCreateMutex();
    }
    if (!s_wake_sound_lock) {
        s_wake_sound_lock = xSemaphoreCreateMutex();
    }
    if (!s_wake_verifier_lock) {
        s_wake_verifier_lock = xSemaphoreCreateMutex();
    }
    if (!s_capture_ring_lock) {
        s_capture_ring_lock = xSemaphoreCreateMutex();
    }
    if (!s_capture_ring_lock) {
        set_last_error("capture ring lock alloc failed");
        return ESP_ERR_NO_MEM;
    }
#if TATER_BOARD_ATOM_ECHO
    if (!s_atom_boundary_task) {
        s_atom_boundary_task = xTaskCreateStaticPinnedToCore(
            boundary_session_task, "wake_boundary", sizeof(s_atom_boundary_task_stack),
            nullptr, 5, s_atom_boundary_task_stack, &s_atom_boundary_task_buffer, 0);
        if (!s_atom_boundary_task) return ESP_ERR_NO_MEM;
    }
    // Reserve the model arena first; history uses small independent blocks.
    (void)ensure_wake_arena();
    if (tater_wake_boundary_asset()) (void)ensure_capture_ring();
#endif

    FrontendFillConfigWithDefaults(&s_frontend_config);
    s_frontend_config.window.size_ms = kFeatureDurationMs;
    s_frontend_config.window.step_size_ms = kFeatureStepMs;
    s_frontend_config.filterbank.num_channels = kFeatureSize;
    s_frontend_config.filterbank.lower_band_limit = kFilterbankLowerBandLimit;
    s_frontend_config.filterbank.upper_band_limit = kFilterbankUpperBandLimit;
    s_frontend_config.noise_reduction.smoothing_bits = kNoiseReductionSmoothingBits;
    s_frontend_config.noise_reduction.even_smoothing = kNoiseReductionEvenSmoothing;
    s_frontend_config.noise_reduction.odd_smoothing = kNoiseReductionOddSmoothing;
    s_frontend_config.noise_reduction.min_signal_remaining = kNoiseReductionMinSignalRemaining;
    s_frontend_config.pcan_gain_control.enable_pcan = kPcanGainControlEnablePcan;
    s_frontend_config.pcan_gain_control.strength = kPcanGainControlStrength;
    s_frontend_config.pcan_gain_control.offset = kPcanGainControlOffset;
    s_frontend_config.pcan_gain_control.gain_bits = kPcanGainControlGainBits;
    s_frontend_config.log_scale.enable_log = kLogScaleEnableLog;
    s_frontend_config.log_scale.scale_shift = kLogScaleScaleShift;
    if (!FrontendPopulateState(&s_frontend_config, &s_frontend_state, kAudioSampleRate)) {
        set_last_error("frontend populate failed");
        ESP_LOGE(TAG, "frontend populate failed");
        return ESP_FAIL;
    }
    s_frontend_ready = true;
    s_boundary_frontend_config = s_frontend_config;
#if TATER_BOARD_ATOM_ECHO
    // The boundary session owns both the shared tensor arena and frontend.
    s_boundary_frontend_ready = s_frontend_ready;
#else
    if (!FrontendPopulateState(&s_boundary_frontend_config, &s_boundary_frontend_state, kAudioSampleRate)) {
        ESP_LOGW(TAG, "wake boundary frontend populate failed");
        s_boundary_frontend_ready = false;
    } else {
        s_boundary_frontend_ready = true;
    }
#endif
    ESP_LOGI(
        TAG,
        "microfrontend ready sample_rate=%d window_ms=%d step_ms=%d channels=%d band=%.0f-%.0f",
        kAudioSampleRate,
        kFeatureDurationMs,
        kFeatureStepMs,
        kFeatureSize,
        (double)kFilterbankLowerBandLimit,
        (double)kFilterbankUpperBandLimit
    );

    const tater_wake_model_asset_t *default_model = tater_wake_model_asset_lookup("hey_tater");
    if (!configure_wake_model(default_model)) {
        return ESP_FAIL;
    }
#if TATER_BOARD_ATOM_ECHO
    ESP_LOGI(TAG, "Atom shared model arena: %u bytes; boundary validated=%d used=%u heap=%u largest=%u",
        (unsigned)kWakeArenaSize, s_atom_boundary_validated, (unsigned)s_atom_boundary_arena_used,
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
#else
    if (!s_boundary_ready) {
        ESP_LOGW(TAG, "embedded wake boundary unavailable; wake detection will use legacy start");
    }
    (void)ensure_capture_ring();
#endif
#if defined(TATER_ROOM_VERIFIER_ENABLED)
    tater_room_verifier::start();
#endif
    ESP_LOGI(
        TAG,
        "microWakeWord ready active_model=%s frontend=tflm_microfrontend wake_arena=%u wake_used=%u wake_psram=%d",
        s_active_wake_word,
        (unsigned)kWakeArenaSize,
        (unsigned)s_wake_arena_used,
        s_wake_arena_psram
    );
    return ESP_OK;
}

extern "C" bool tater_wake_engine_ready(void)
{
    return s_ready;
}

extern "C" bool tater_wake_engine_background_download_active(void)
{
    bool model_running = false;
    bool sound_running = false;
    if (s_custom_model_lock) {
        xSemaphoreTake(s_custom_model_lock, portMAX_DELAY);
    }
    model_running = s_custom_download_running;
    if (s_custom_model_lock) {
        xSemaphoreGive(s_custom_model_lock);
    }
    if (s_wake_sound_lock) {
        xSemaphoreTake(s_wake_sound_lock, portMAX_DELAY);
    }
    sound_running = s_wake_sound_download_running;
    if (s_wake_sound_lock) {
        xSemaphoreGive(s_wake_sound_lock);
    }
    return model_running || sound_running;
}

extern "C" void tater_wake_engine_reset(void)
{
    reset_buffers();
    if (s_wake_interpreter) {
        (void)s_wake_interpreter->Reset();
    }
}

extern "C" void tater_wake_engine_set_timer_stop_mode(bool enabled)
{
    s_timer_stop_mode_requested = enabled;
}

extern "C" void tater_wake_engine_verification_result(
    uint32_t request_id,
    bool accepted,
    bool fail_open,
    const char *reason
)
{
    complete_wake_verification(request_id, accepted, fail_open, reason);
}

extern "C" void tater_wake_engine_poll(void)
{
#if TATER_BOARD_ATOM_ECHO
    bool inference_idle = false;
    if (s_atom_restore_pending.load() && !tater_ota_is_running() && !s_atom_inference_busy.load()
            && !s_boundary_session_running.load() && !tater_protocol_voice_active()
            && (s_setup_diagnostics || tater_protocol_can_start_local_wake())
            && esp_timer_get_time() >= s_atom_restore_after_us
            && s_atom_inference_busy.compare_exchange_strong(inference_idle, true)) {
        struct RestoreScope {
            ~RestoreScope() { s_atom_inference_busy.store(false); }
        } restore_scope;
        // Playback's task and decoder have now finished. Release small I2S
        // allocations before rebuilding the arena and segmented audio history.
        // Keep inference paused until the microphone has its DMA back.
        tater_protocol_prepare_wake_memory();
        tater_audio_atom_suspend_microphone();
        s_atom_memory_restoring = true;
        s_atom_capture_suspended.store(false);
        const auto *settings = tater_live_settings_get();
        consume_pending_custom_model(settings);
        bool restored = ensure_selected_wake_model(settings)
            && (!s_atom_boundary_validated || ensure_capture_ring());
        s_atom_memory_restoring = false;
        esp_err_t audio_err = tater_audio_atom_resume_microphone();
        if (restored && audio_err == ESP_OK) {
            // A new playback request can cancel restoration while waiting
            // for this inference reservation. Preserve its pause request.
            if (s_atom_restore_pending.exchange(false)) s_atom_playback_hold.store(false);
            ESP_LOGI(TAG, "Atom wake buffers restored after playback");
        } else {
            // A late server message can temporarily split the free block.
            // Do not keep a partially rebuilt PCM ring pinned across retries;
            // release both reservations so the next attempt can coalesce it.
            if (s_capture_ring_lock) xSemaphoreTake(s_capture_ring_lock, portMAX_DELAY);
            free_atom_capture_audio();
            s_atom_capture_suspended.store(true);
            if (s_capture_ring_lock) xSemaphoreGive(s_capture_ring_lock);
            if (s_wake_arena) suspend_atom_wake_inference();
            s_atom_restore_after_us = esp_timer_get_time() + 1000000;
        }
    }
#endif
    // Keep timeout handling independent of microphone reads, playback, model
    // loading, and wake inference without adding another FreeRTOS task.
    poll_wake_verification_timeout();
    poll_capture_upload();
}

extern "C" void tater_wake_engine_set_setup_diagnostics(bool enabled)
{
    s_setup_diagnostics = TATER_BOARD_ATOM_ECHO && enabled;
}

extern "C" bool tater_wake_engine_prepare_playback(void)
{
#if TATER_BOARD_ATOM_ECHO
    s_atom_restore_pending.store(false);
    s_atom_playback_hold.store(true);
    int64_t deadline = esp_timer_get_time() + 100000;
    while (s_atom_inference_busy.load()) {
        if (esp_timer_get_time() >= deadline) {
            s_atom_playback_hold.store(false);
            return false;
        }
        vTaskDelay(1);
    }
    // Wake acknowledgements can overlap a boundary session, whose shared
    // interpreter and history must remain intact.
    if (!s_boundary_session_running.load()) {
        suspend_atom_wake_inference();
        // History is not used while the half-duplex speaker owns I2S. MP3
        // decoding needs this memory, too; rebuild history before inference.
        if (s_capture_ring_lock) xSemaphoreTake(s_capture_ring_lock, portMAX_DELAY);
        free_atom_capture_audio();
        s_atom_capture_suspended.store(true);
        if (s_capture_ring_lock) xSemaphoreGive(s_capture_ring_lock);
        tater_protocol_prepare_wake_memory();
    }
#endif
    return true;
}

extern "C" void tater_wake_engine_finish_playback(void)
{
#if TATER_BOARD_ATOM_ECHO
    // Allow the playback task's remaining messages and stack cleanup to
    // finish before the service loop rebuilds wake memory.
    s_atom_restore_after_us = esp_timer_get_time() + 250000;
    s_atom_restore_pending.store(true);
#endif
}

extern "C" void tater_wake_engine_note_audio(const int16_t *pcm, size_t sample_count)
{
    if (!pcm || sample_count == 0) {
        return;
    }
    append_capture_audio(pcm, sample_count);

    uint64_t sum_squares = 0;
    uint64_t sum_abs = 0;
    int32_t peak = 0;
    int32_t min_sample = INT16_MAX;
    int32_t max_sample = INT16_MIN;

    for (size_t i = 0; i < sample_count; i++) {
        int32_t sample = pcm[i];
        int32_t abs_sample = sample < 0 ? (sample == INT16_MIN ? 32768 : -sample) : sample;
        if (abs_sample > peak) {
            peak = abs_sample;
        }
        if (sample < min_sample) {
            min_sample = sample;
        }
        if (sample > max_sample) {
            max_sample = sample;
        }
        sum_abs += (uint32_t)abs_sample;
        sum_squares += (uint64_t)(sample * sample);
    }

    s_audio_samples_seen += sample_count;
    s_audio_chunks_seen++;
    if (peak > 0) {
        s_audio_nonzero_chunks++;
    }
    s_audio_last_rms = static_cast<float>(std::sqrt(static_cast<double>(sum_squares) / static_cast<double>(sample_count)));
    s_audio_last_abs_mean = static_cast<float>(static_cast<double>(sum_abs) / static_cast<double>(sample_count));
    s_audio_last_peak = peak;
    s_audio_last_min = min_sample;
    s_audio_last_max = max_sample;
    s_audio_last_update_us = esp_timer_get_time();
#if defined(TATER_ROOM_VERIFIER_ENFORCE)
    if (s_room_verifier_deadline_us && tater_protocol_voice_active()) {
        s_room_verifier_deadline_us = 0;
        s_boundary_reset_pending.store(true);
    }
#endif
}

extern "C" void tater_wake_engine_process(const int16_t *pcm, size_t sample_count)
{
#if TATER_BOARD_ATOM_ECHO
    if (s_atom_playback_hold.load()) return;
    s_atom_inference_busy.store(true);
    struct InferenceScope {
        ~InferenceScope() { s_atom_inference_busy.store(false); }
    } inference_scope;
#endif
    if (s_boundary_session_running.load(std::memory_order_acquire)) {
        return;
    }
#if TATER_BOARD_ATOM_ECHO
    bool idle_wake = s_setup_diagnostics || tater_protocol_can_start_local_wake();
    if (s_atom_playback_hold.load()
            || ((!idle_wake || !tater_live_settings_wake_enabled()) && !s_timer_stop_mode_requested)) {
        // Pause inference during capture and replies. Keep the reservation
        // while the first handshake or a reconnect is
        // pending. Small WebSocket/JSON allocations can otherwise fragment
        // the released block before local wake becomes available again.
        if (!s_atom_playback_hold.load()
                && (tater_protocol_voice_active() || !tater_live_settings_wake_enabled())) {
            suspend_atom_wake_inference();
        }
        return;
    }
    if (!s_wake_arena) {
        s_atom_playback_hold.store(true);
        s_atom_restore_after_us = esp_timer_get_time() + 250000;
        s_atom_restore_pending.store(true);
        return;
    }
#endif
    if (s_boundary_reset_pending.exchange(false, std::memory_order_acq_rel)) {
        tater_wake_engine_reset();
    }
    const tater_live_settings_t *settings = tater_live_settings_get();
#if defined(TATER_ROOM_VERIFIER_ENFORCE)
    if (poll_room_verifier(settings)) {
        return;
    }
#endif
    bool ota_running = tater_ota_is_running();
    if (s_timer_stop_mode_requested) {
        (void)enter_timer_stop_mode();
    } else if (s_timer_stop_mode_active) {
        (void)restore_saved_wake_model();
    }
    if (!ota_running && !s_timer_stop_mode_requested && !s_timer_stop_mode_active && settings) {
        consume_pending_custom_model(settings);
        (void)ensure_selected_wake_model(settings);
        ensure_selected_wake_sound(settings);
    }
    bool enabled = runtime_enabled();
    if (!enabled) {
        if (s_runtime_was_enabled) {
            tater_wake_engine_reset();
        }
        s_runtime_was_enabled = false;
        return;
    }
    s_runtime_was_enabled = true;

    if (!pcm || sample_count == 0) {
        return;
    }

    process_audio_frontend(pcm, sample_count);
}

extern "C" void tater_wake_engine_add_status(cJSON *payload)
{
    if (!cJSON_IsObject(payload)) {
        return;
    }
    cJSON *wake = cJSON_CreateObject();
    cJSON_AddBoolToObject(wake, "ready", s_ready);
    cJSON_AddStringToObject(wake, "active_wake_word", s_active_wake_word);
#if defined(TATER_ROOM_VERIFIER_ENABLED)
    tater_room_verifier::add_status(wake);
#endif
#if TATER_BOARD_ATOM_ECHO
    cJSON_AddBoolToObject(wake, "runtime_enabled", s_runtime_was_enabled);
    cJSON_AddStringToObject(wake, "active_model_source", s_active_model_source);
    cJSON_AddStringToObject(wake, "active_model_url", s_active_model_url);
    cJSON_AddNumberToObject(wake, "custom_cache_hits", s_custom_cache_hits);
    cJSON_AddBoolToObject(wake, "custom_download_running", s_custom_download_running);
    cJSON_AddNumberToObject(wake, "custom_download_failures", s_custom_download_failures);
    cJSON_AddNumberToObject(wake, "inferences", s_inference_count);
    cJSON_AddNumberToObject(wake, "detections", s_detection_count);
    cJSON_AddStringToObject(wake, "last_error", s_last_error);
    cJSON_AddNumberToObject(wake, "verify_fail_open", s_wake_verifier_fail_open);
    cJSON_AddNumberToObject(wake, "verify_rejections", s_wake_verifier_rejections);
    cJSON *capture = cJSON_CreateObject();
    cJSON_AddNumberToObject(capture, "uploads", s_capture_upload_count.load());
    cJSON_AddNumberToObject(capture, "upload_failures", s_capture_upload_failures.load());
    cJSON_AddNumberToObject(capture, "upload_skipped", s_capture_upload_skipped.load());
    cJSON_AddItemToObject(wake, "capture", capture);
    cJSON *boundary = cJSON_CreateObject();
    cJSON_AddBoolToObject(boundary, "ready", s_atom_boundary_validated);
    cJSON_AddBoolToObject(boundary, "history_ready", s_capture_ring != nullptr);
    cJSON_AddNumberToObject(boundary, "estimates", s_boundary_estimates);
    cJSON_AddNumberToObject(boundary, "failures", s_boundary_failures);
    cJSON_AddNumberToObject(boundary, "last_score", s_last_boundary_score);
    cJSON_AddItemToObject(wake, "boundary", boundary);
    cJSON_AddItemToObject(payload, "wake_engine", wake);
#else
    cJSON_AddStringToObject(wake, "active_wake_label", s_active_wake_label);
    cJSON_AddStringToObject(wake, "active_model_source", s_active_model_source);
    cJSON_AddStringToObject(wake, "active_model_url", s_active_model_url);
    bool custom_download_running = false;
    char custom_download_url[256] = {0};
    if (s_custom_model_lock) {
        xSemaphoreTake(s_custom_model_lock, portMAX_DELAY);
    }
    custom_download_running = s_custom_download_running;
    std::snprintf(custom_download_url, sizeof(custom_download_url), "%s", s_downloading_custom_url);
    if (s_custom_model_lock) {
        xSemaphoreGive(s_custom_model_lock);
    }
    cJSON_AddBoolToObject(wake, "custom_download_running", custom_download_running);
    cJSON_AddStringToObject(wake, "custom_download_url", custom_download_url);
    cJSON_AddBoolToObject(wake, "custom_download_deferred_for_ota", s_custom_download_deferred_for_ota);
    cJSON_AddNumberToObject(wake, "custom_download_failures", s_custom_download_failures);
    cJSON_AddNumberToObject(wake, "custom_cache_hits", s_custom_cache_hits);
    cJSON_AddNumberToObject(wake, "custom_cache_writes", s_custom_cache_writes);
    cJSON_AddNumberToObject(wake, "custom_cache_failures", s_custom_cache_failures);
    bool wake_sound_download_running = false;
    char wake_sound_download_url[192] = {0};
    if (s_wake_sound_lock) {
        xSemaphoreTake(s_wake_sound_lock, portMAX_DELAY);
    }
    wake_sound_download_running = s_wake_sound_download_running;
    std::snprintf(wake_sound_download_url, sizeof(wake_sound_download_url), "%s", s_downloading_wake_sound_url);
    if (s_wake_sound_lock) {
        xSemaphoreGive(s_wake_sound_lock);
    }
    cJSON_AddBoolToObject(wake, "wake_sound_download_running", wake_sound_download_running);
    cJSON_AddStringToObject(wake, "wake_sound_download_url", wake_sound_download_url);
    cJSON_AddBoolToObject(wake, "wake_sound_download_deferred_for_ota", s_wake_sound_download_deferred_for_ota);
    cJSON_AddNumberToObject(wake, "wake_sound_cache_hits", s_wake_sound_cache_hits);
    cJSON_AddNumberToObject(wake, "wake_sound_cache_writes", s_wake_sound_cache_writes);
    cJSON_AddNumberToObject(wake, "wake_sound_cache_failures", s_wake_sound_cache_failures);
    cJSON_AddNumberToObject(wake, "wake_sound_download_failures", s_wake_sound_download_failures);
    cJSON_AddStringToObject(wake, "frontend", "tflm_microfrontend");
    cJSON_AddBoolToObject(wake, "frontend_ready", s_frontend_ready);
    cJSON_AddNumberToObject(wake, "feature_frames", s_feature_frames);
    cJSON_AddNumberToObject(wake, "inferences", s_inference_count);
    cJSON_AddNumberToObject(wake, "detections", s_detection_count);
    cJSON_AddNumberToObject(wake, "preprocessor_arena_used", 0);
    cJSON_AddNumberToObject(wake, "wake_arena_used", (double)s_wake_arena_used);
    cJSON_AddBoolToObject(wake, "wake_arena_psram", s_wake_arena_psram);
    cJSON *boundary = cJSON_CreateObject();
    cJSON_AddBoolToObject(boundary, "ready",
#if TATER_BOARD_ATOM_ECHO
        s_atom_boundary_validated
#else
        s_boundary_ready
#endif
    );
#if TATER_BOARD_ATOM_ECHO
    cJSON_AddBoolToObject(boundary, "arena_shared", true);
    cJSON_AddNumberToObject(boundary, "shared_arena_used", (double)s_atom_boundary_arena_used);
#endif
    cJSON_AddNumberToObject(boundary, "threshold", s_boundary_threshold);
    cJSON_AddNumberToObject(boundary, "arena_used", (double)s_boundary_arena_used);
    cJSON_AddBoolToObject(boundary, "arena_psram", s_boundary_arena_psram);
    cJSON_AddNumberToObject(boundary, "estimates", s_boundary_estimates);
    cJSON_AddNumberToObject(boundary, "failures", s_boundary_failures);
    cJSON_AddNumberToObject(boundary, "last_score", s_last_boundary_score);
    cJSON_AddNumberToObject(boundary, "last_offset_ms", s_last_boundary_offset_ms);
    cJSON_AddItemToObject(wake, "boundary", boundary);
    cJSON_AddNumberToObject(wake, "last_raw_score", s_last_raw_score);
    cJSON_AddNumberToObject(wake, "last_score", s_last_score);
    cJSON_AddNumberToObject(wake, "last_average", s_last_average);
    cJSON_AddNumberToObject(wake, "last_peak", s_last_peak);
    cJSON_AddNumberToObject(wake, "last_probability_threshold", s_last_probability_threshold);
    cJSON_AddNumberToObject(wake, "last_peak_threshold", s_last_peak_threshold);
    cJSON_AddStringToObject(wake, "last_detection_profile", s_last_detection_profile);
    cJSON_AddNumberToObject(wake, "last_active_windows", s_last_active_window_count);
    cJSON_AddNumberToObject(wake, "last_min_active_windows", s_last_min_active_windows);
    cJSON_AddNumberToObject(wake, "last_rise_score", s_last_rise_score);
    cJSON_AddBoolToObject(wake, "last_verification_required", s_last_verification_required);
    cJSON_AddStringToObject(wake, "last_reject_reason", s_last_reject_reason);
    cJSON_AddStringToObject(wake, "last_error", s_last_error);
    cJSON_AddBoolToObject(wake, "runtime_enabled", s_runtime_was_enabled);
    cJSON_AddBoolToObject(wake, "timer_stop_mode_requested", s_timer_stop_mode_requested);
    cJSON_AddBoolToObject(wake, "timer_stop_mode_active", s_timer_stop_mode_active);
    bool verifier_pending = false;
    uint32_t verifier_pending_id = 0;
    uint32_t verifier_count = 0;
    uint32_t verifier_rejections = 0;
    uint32_t verifier_fail_open = 0;
    char verifier_reason[64] = "";
    if (s_wake_verifier_lock) {
        xSemaphoreTake(s_wake_verifier_lock, portMAX_DELAY);
    }
    verifier_pending = s_wake_verifier_pending;
    verifier_pending_id = s_wake_verifier_pending_id;
    verifier_count = s_wake_verifier_count;
    verifier_rejections = s_wake_verifier_rejections;
    verifier_fail_open = s_wake_verifier_fail_open;
    std::snprintf(verifier_reason, sizeof(verifier_reason), "%s", s_wake_verifier_last_reason);
    if (s_wake_verifier_lock) {
        xSemaphoreGive(s_wake_verifier_lock);
    }
    cJSON *verifier = cJSON_CreateObject();
    cJSON_AddBoolToObject(verifier, "pending", verifier_pending);
    cJSON_AddNumberToObject(verifier, "pending_id", verifier_pending_id);
    cJSON_AddNumberToObject(verifier, "completed", verifier_count);
    cJSON_AddNumberToObject(verifier, "rejections", verifier_rejections);
    cJSON_AddNumberToObject(verifier, "fail_open", verifier_fail_open);
    cJSON_AddStringToObject(verifier, "last_reason", verifier_reason);
    cJSON_AddItemToObject(wake, "verifier", verifier);
    cJSON *capture = cJSON_CreateObject();
    cJSON_AddBoolToObject(capture, "upload_running", s_capture_upload_running.load());
    cJSON_AddBoolToObject(capture, "upload_pending", s_pending_capture_upload.load() != nullptr);
    cJSON_AddNumberToObject(capture, "streaming_version", tater_live_settings_get()->wake_audio_streaming_version);
    cJSON_AddBoolToObject(capture, "relay_pending", s_native_capture_pending_id.load() != 0);
    cJSON_AddNumberToObject(capture, "upload_deferred", s_capture_upload_deferred.load());
    cJSON_AddNumberToObject(capture, "upload_skipped", s_capture_upload_skipped.load());
    cJSON_AddNumberToObject(capture, "uploads", s_capture_upload_count.load());
    cJSON_AddNumberToObject(capture, "upload_failures", s_capture_upload_failures.load());
    cJSON_AddStringToObject(capture, "last_event_type", s_capture_last_event_type);
    cJSON_AddStringToObject(capture, "last_error", s_capture_last_error);
    size_t capture_samples = capture_audio_sample_count();
    cJSON_AddNumberToObject(capture, "buffer_samples", (double)capture_samples);
    cJSON_AddNumberToObject(capture, "buffer_seconds", (double)capture_samples / (double)kAudioSampleRate);
    cJSON_AddBoolToObject(capture, "buffer_psram", s_capture_ring_psram);
    cJSON_AddBoolToObject(capture, "close_miss_pending", s_pending_close_miss.active);
    cJSON_AddItemToObject(wake, "capture", capture);
    cJSON *mic = cJSON_CreateObject();
    cJSON_AddNumberToObject(mic, "samples_seen", (double)s_audio_samples_seen);
    cJSON_AddNumberToObject(mic, "chunks_seen", s_audio_chunks_seen);
    cJSON_AddNumberToObject(mic, "nonzero_chunks", s_audio_nonzero_chunks);
    cJSON_AddNumberToObject(mic, "last_rms", s_audio_last_rms);
    cJSON_AddNumberToObject(mic, "last_abs_mean", s_audio_last_abs_mean);
    cJSON_AddNumberToObject(mic, "last_peak", s_audio_last_peak);
    cJSON_AddNumberToObject(mic, "last_min", s_audio_last_min);
    cJSON_AddNumberToObject(mic, "last_max", s_audio_last_max);
    int64_t age_ms = s_audio_last_update_us > 0 ? (esp_timer_get_time() - s_audio_last_update_us) / 1000 : -1;
    cJSON_AddNumberToObject(mic, "last_age_ms", (double)age_ms);
    cJSON_AddItemToObject(wake, "mic", mic);
    cJSON *feature = cJSON_CreateObject();
    cJSON_AddNumberToObject(feature, "last_min", s_feature_last_min);
    cJSON_AddNumberToObject(feature, "last_max", s_feature_last_max);
    cJSON_AddNumberToObject(feature, "last_mean", s_feature_last_mean);
    cJSON_AddItemToObject(wake, "feature", feature);
    cJSON_AddItemToObject(payload, "wake_engine", wake);
#endif
}
