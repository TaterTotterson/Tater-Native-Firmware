#include "observe.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"

#include "assets.h"
#include "verifier_api.h"
#include "wake_engine.h"

extern "C" {
#include "network_manager.h"
#include "ota_update.h"
#include "tater_protocol.h"
#include "task_cleanup.h"
}

namespace tater_verifier {
const int8_t *kAdapterWeight = nullptr;
}

namespace tater_room_verifier {
namespace {
using namespace tater_verifier;

constexpr char kTag[] = "room_verifier";
#if defined(TATER_ROOM_VERIFIER_ENFORCE)
constexpr char kMode[] = "enforce";
#else
constexpr char kMode[] = "observe";
#endif
constexpr size_t kArenaBytes = 128 * 1024;
constexpr uint32_t kPsram = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;

extern const uint8_t builtin_profile_start[] asm("_binary_hey_tater_verifier_profile_json_start");
extern const uint8_t builtin_profile_end[] asm("_binary_hey_tater_verifier_profile_json_end");
constexpr int kFramesPerChunk = 17;
constexpr size_t kLogitCount = kPhoneFrames * kPdfCount;

TaskHandle_t worker = nullptr;
int16_t *pcm = nullptr;
const uint8_t *weights = nullptr;
Profile *builtin_profile = nullptr;
Profile *selected_profile = nullptr;
Profile *job_profile = nullptr;
std::atomic<bool> ready{false};
std::atomic<bool> busy{false};
std::atomic<Result> last_result{Result::Unavailable};
std::atomic<uint32_t> skipped{0};
std::atomic<uint32_t> failures{0};
std::atomic<uint32_t> observed{0};
std::atomic<uint32_t> would_reject{0};
std::atomic<bool> active{false};
std::atomic<float> cutoff{0.0f};
std::atomic<float> last_score{0.0f};
std::atomic<uint32_t> last_ms{0};
std::atomic<uint32_t> arena_bytes{0};

template <typename T>
using PsramPtr = std::unique_ptr<T, decltype(&heap_caps_free)>;

template <typename T>
PsramPtr<T> allocate(size_t count)
{
    return {static_cast<T *>(heap_caps_aligned_alloc(16, sizeof(T) * count, kPsram)), heap_caps_free};
}

bool matches(const TfLiteTensor *tensor, int frames, int channels)
{
    return tensor && tensor->type == kTfLiteInt8 && tensor->bytes == static_cast<size_t>(frames * channels)
        && tensor->dims && tensor->dims->size == 4 && tensor->dims->data[0] == 1
        && tensor->dims->data[1] == frames && tensor->dims->data[2] == 1 && tensor->dims->data[3] == channels;
}

void run()
{
    PsramPtr<uint8_t> acoustic(nullptr, heap_caps_free);
    if (!weights) {
        acoustic = allocate<uint8_t>(kAcousticModelBytes + kAdaptationBlobBytes);
        if (!acoustic) return;
        weights = load_cached_assets(acoustic.get());
        while (!weights) {
            if (tater_network_is_connected() && !tater_ota_is_running()
                && !tater_wake_engine_background_download_active() && !tater_protocol_voice_active()) {
                if (download_assets(acoustic.get())) {
                    weights = acoustic.get();
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(30000));
            } else {
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
        }
    }

    auto arena = allocate<uint8_t>(kArenaBytes);
    auto audio = allocate<int16_t>(kPcmSamples);
    auto coefficients = allocate<float>(kMfccValues);
    auto scores = allocate<int8_t>(kLogitCount);
    auto workspace = allocate<float>(kPhoneCount * (kPhoneFrames + 1));
    auto request = allocate<Profile>(1);
    if (!arena || !audio || !coefficients || !scores || !workspace || !request) {
        return;
    }

    const auto *model = tflite::GetModel(weights);
    if (model->version() != TFLITE_SCHEMA_VERSION) {
        return;
    }
    tflite::MicroMutableOpResolver<3> resolver;
    if (resolver.AddConv2D() != kTfLiteOk || resolver.AddAdd() != kTfLiteOk || resolver.AddRelu() != kTfLiteOk) {
        return;
    }
    tflite::MicroInterpreter interpreter(model, resolver, arena.get(), kArenaBytes);
    if (interpreter.AllocateTensors() != kTfLiteOk) {
        return;
    }
    auto *features = interpreter.input(0);
    auto *adaptation = interpreter.input(1);
    if (matches(features, 1, kAdaptationChunkBytes)) {
        std::swap(features, adaptation);
    }
    auto *output = interpreter.output(0);
    if (!matches(features, 76, 40) || !matches(adaptation, 1, kAdaptationChunkBytes)
        || !matches(output, kFramesPerChunk, kPdfCount)) {
        return;
    }

    kAdapterWeight = reinterpret_cast<const int8_t *>(weights + kAcousticModelBytes);
    pcm = audio.get();
    job_profile = request.get();
    arena_bytes.store(interpreter.arena_used_bytes());
    ready.store(true);
    ESP_LOGI(kTag, "ready mode=%s arena=%u", kMode, static_cast<unsigned>(arena_bytes.load()));

    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        const int64_t start_us = esp_timer_get_time();
        tater_mfcc(pcm, coefficients.get());
        vTaskDelay(1);
        bool ok = true;
        for (int chunk = 0; chunk < kInputChunks; ++chunk) {
            tater_make_chunk(coefficients.get(), chunk, features->data.int8, adaptation->data.int8);
            if (interpreter.Invoke() != kTfLiteOk) {
                ok = false;
                break;
            }
            const int first = chunk * kFramesPerChunk;
            const int frame_count = std::min(kFramesPerChunk, kPhoneFrames - first);
            std::memcpy(scores.get() + first * kPdfCount, output->data.int8, frame_count * kPdfCount);
            vTaskDelay(1);
        }
        const double score = ok ? tater_phone_score_with_workspace(
            *job_profile, scores.get(), output->params.scale, nullptr, workspace.get()) : NAN;
        if (std::isfinite(score)) {
            const double threshold = job_profile->threshold;
            const bool reject = score < threshold;
            const unsigned elapsed = (esp_timer_get_time() - start_us) / 1000;
            last_score.store(static_cast<float>(score));
            last_ms.store(elapsed);
            if (reject) {
                would_reject.fetch_add(1);
            }
            observed.fetch_add(1);
            last_result.store(reject ? Result::Reject : Result::Accept);
            char log[112];
            std::snprintf(log, sizeof(log), "Room wake verifier: %s (score %.3f, cutoff %.3f, %u ms)",
#if defined(TATER_ROOM_VERIFIER_ENFORCE)
                reject ? "rejected" : "accepted", score, threshold, elapsed);
#else
                reject ? "would reject" : "would accept", score, threshold, elapsed);
#endif
            ESP_LOGI(kTag, "%s", log);
            tater_protocol_send_log("info", log);
        } else {
            failures.fetch_add(1);
            last_result.store(Result::Unavailable);
            ESP_LOGW(kTag, "verifier inference failed");
        }
        busy.store(false);
    }
}

void task(void *)
{
    run();
    failures.fetch_add(1);
    ESP_LOGW(kTag, "verifier unavailable: model or PSRAM initialization failed");
    tater_task_delete_current(true);
}
}  // namespace

void start()
{
    weights = map_test_assets();
    if (xTaskCreatePinnedToCoreWithCaps(task, "wake_room_verify", 20 * 1024, nullptr,
            tskIDLE_PRIORITY + 1, &worker, 0, kPsram) != pdPASS) {
        failures.fetch_add(1);
        ESP_LOGW(kTag, "verifier unavailable: PSRAM task creation failed");
    }
}

void select_profile(Profile *profile, const char *wake_word)
{
    if (selected_profile && selected_profile != builtin_profile) heap_caps_free(selected_profile);
    selected_profile = profile;
    cutoff.store(profile ? static_cast<float>(profile->threshold) : 0.0f);
    active.store(profile != nullptr);
    if (profile) {
        ESP_LOGI(kTag, "profile active mode=%s phrase=%s cutoff=%.4f", kMode, wake_word, profile->threshold);
    }
}

void select_builtin(bool enabled)
{
    if (enabled && !builtin_profile) {
        auto profile = allocate<Profile>(1);
        if (profile && parse_profile(builtin_profile_start, builtin_profile_end - builtin_profile_start,
                kBuiltinDetectorSha256, profile.get())) {
            builtin_profile = profile.release();
        }
    }
    select_profile(enabled ? builtin_profile : nullptr, "hey_tater");
}

bool detector_policy(float *threshold, uint8_t *window)
{
    if (!selected_profile) return false;
    *threshold = selected_profile->detector_threshold;
    *window = selected_profile->detector_window;
    return true;
}

Result check(uint64_t trigger_end_sample)
{
    if (!selected_profile) return Result::NotApplicable;
    bool expected_idle = false;
    if (trigger_end_sample < kPcmSamples || !ready.load()
        || !busy.compare_exchange_strong(expected_idle, true)) {
        skipped.fetch_add(1);
        return Result::Unavailable;
    }
    if (!tater_wake_engine_read_capture_samples(trigger_end_sample - kPcmSamples, pcm, kPcmSamples)) {
        skipped.fetch_add(1);
        busy.store(false);
        return Result::Unavailable;
    }
    *job_profile = *selected_profile;
    last_result.store(Result::Pending);
    xTaskNotifyGive(worker);
    return Result::Pending;
}

Result result()
{
    return last_result.load();
}

void record_timeout()
{
    failures.fetch_add(1);
}

void add_status(cJSON *wake, bool enabled)
{
    cJSON *status = cJSON_AddObjectToObject(wake, "room_verifier");
    if (!status) {
        return;
    }
    const bool selected = active.load();
    cJSON_AddBoolToObject(status, "enabled", enabled);
    cJSON_AddBoolToObject(status, "profile_available", selected);
    cJSON_AddStringToObject(status, "mode", enabled && selected ? kMode : "off");
    cJSON_AddBoolToObject(status, "ready", enabled && selected && ready.load());
    cJSON_AddNumberToObject(status, "observed", observed.load());
    cJSON_AddNumberToObject(status, "would_reject", would_reject.load());
    cJSON_AddNumberToObject(status, "skipped", skipped.load());
    cJSON_AddNumberToObject(status, "failures", failures.load());
    cJSON_AddNumberToObject(status, "arena_bytes", arena_bytes.load());
    if (!enabled || !selected) return;

    cJSON_AddNumberToObject(status, "threshold", cutoff.load());
    if (observed.load()) {
        cJSON_AddNumberToObject(status, "last_score", last_score.load());
        cJSON_AddNumberToObject(status, "last_ms", last_ms.load());
    }
}

}  // namespace tater_room_verifier
