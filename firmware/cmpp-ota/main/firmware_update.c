/* SPDX-License-Identifier: Apache-2.0 */
#include "firmware_update.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "device_identity.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "psa/crypto.h"

#define SLOT_SIZE 2031616
#define URL_LIMIT 512

typedef struct {
    char url[URL_LIMIT + 1];
    uint8_t digest[32];
    size_t size;
    const esp_partition_t *target;
} update_job_t;

typedef struct {
    const char *phase;
    const char *error;
    size_t received;
    size_t size;
    bool busy;
} update_state_t;

static portMUX_TYPE state_lock = portMUX_INITIALIZER_UNLOCKED;
static update_state_t progress = {.phase = "idle"};
static esp_timer_handle_t trial_timer;

static void reboot_trial(void *unused)
{
    (void)unused;
    /* A reset during PENDING_VERIFY rolls back in the bootloader. */
    esp_restart();
}

esp_err_t firmware_update_boot(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    esp_err_t err = esp_ota_get_state_partition(running, &state);
    if (err != ESP_OK) return err;
    if (state == ESP_OTA_IMG_PENDING_VERIFY) {
        const esp_timer_create_args_t args = {.callback = reboot_trial, .name = "ota_trial"};
        err = esp_timer_create(&args, &trial_timer);
        if (err != ESP_OK) return err;
        return esp_timer_start_once(trial_timer, 90000000);
    }
    const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);
    if (other && esp_ota_get_state_partition(other, &state) == ESP_OK &&
        (state == ESP_OTA_IMG_ABORTED || state == ESP_OTA_IMG_INVALID)) {
        progress.phase = "rolled_back";
        progress.error = "trial_boot_failed";
    }
    return ESP_OK;
}

esp_err_t firmware_update_confirm(void)
{
    if (!trial_timer) return ESP_OK;
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err != ESP_OK) return err;
    ESP_ERROR_CHECK(esp_timer_stop(trial_timer));
    ESP_ERROR_CHECK(esp_timer_delete(trial_timer));
    trial_timer = NULL;
    return ESP_OK;
}

static int hex_digit(unsigned char value)
{
    if (value >= '0' && value <= '9') return value - '0';
    value = (unsigned char)tolower(value);
    return value >= 'a' && value <= 'f' ? value - 'a' + 10 : -1;
}

static bool valid_url(const char *url)
{
    if (!url || strlen(url) > URL_LIMIT) return false;
    const char *host;
    if (strncmp(url, "https://", 8) == 0) host = url + 8;
    else if (strncmp(url, "http://", 7) == 0) host = url + 7;
    else return false;
    size_t authority = strcspn(host, "/?#");
    if (!authority || memchr(host, '@', authority) || strchr(host, '#')) return false;
    for (const unsigned char *p = (const unsigned char *)host; *p; ++p) {
        if (*p <= ' ' || *p == 127 || *p == '\\') return false;
    }
    return true;
}

static cmpp_status_t validate(void *ctx, const cmpp_value_t *args)
{
    (void)ctx;
    if (!args || args->type != CMPP_VALUE_OBJECT || args->as.object.count != 3)
        return CMPP_ERR_INVALID_ARGUMENT;
    const char *url = cmpp_value_get_string(cmpp_value_object_get(args, "url"));
    const char *sha = cmpp_value_get_string(cmpp_value_object_get(args, "sha256"));
    int64_t size;
    if (!valid_url(url) || !sha || strlen(sha) != 64 ||
        !cmpp_value_get_int(cmpp_value_object_get(args, "size"), &size) ||
        size <= 0 || size > SLOT_SIZE) return CMPP_ERR_INVALID_ARGUMENT;
    for (size_t i = 0; i < 64; ++i)
        if (hex_digit(sha[i]) < 0) return CMPP_ERR_INVALID_ARGUMENT;
    return CMPP_OK;
}

static const char *install(const update_job_t *job)
{
    const esp_http_client_config_t config = {
        .url = job->url, .timeout_ms = 20000, .disable_auto_redirect = true,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t http = esp_http_client_init(&config);
    if (!http) return "http_init_failed";
    esp_ota_handle_t ota = 0;
    psa_hash_operation_t hash = PSA_HASH_OPERATION_INIT;
    uint8_t block[2048];
    uint8_t digest[32];
    size_t digest_size = 0;
    const char *error = "download_failed";
    if (esp_http_client_open(http, 0) != ESP_OK) goto done;
    int64_t length = esp_http_client_fetch_headers(http);
    if (length < 0 || esp_http_client_get_status_code(http) != 200) goto done;
    error = "size_mismatch";
    if (length != job->size) goto done;

    error = "hash_failed";
    if (psa_crypto_init() != PSA_SUCCESS ||
        psa_hash_setup(&hash, PSA_ALG_SHA_256) != PSA_SUCCESS) goto done;
    error = "ota_begin_failed";
    if (esp_ota_begin(job->target, job->size, &ota) != ESP_OK) goto done;
    size_t received = 0;
    const int64_t deadline = esp_timer_get_time() + 900000000;
    while (received < job->size) {
        error = "download_failed";
        size_t left = job->size - received;
        if (esp_timer_get_time() >= deadline) goto done;
        int n = esp_http_client_read(http, (char *)block, left < sizeof(block) ? left : sizeof(block));
        if (n <= 0) goto done;
        error = "hash_failed";
        if (psa_hash_update(&hash, block, n) != PSA_SUCCESS) goto done;
        error = "ota_write_failed";
        if (esp_ota_write(ota, block, n) != ESP_OK) goto done;
        received += n;
        portENTER_CRITICAL(&state_lock);
        progress.received = received;
        portEXIT_CRITICAL(&state_lock);
    }
    error = "incomplete_response";
    if (!esp_http_client_is_complete_data_received(http)) goto done;
    portENTER_CRITICAL(&state_lock);
    progress.phase = "verifying";
    portEXIT_CRITICAL(&state_lock);
    error = "sha256_mismatch";
    if (psa_hash_finish(&hash, digest, sizeof(digest), &digest_size) != PSA_SUCCESS ||
        digest_size != sizeof(digest) || memcmp(digest, job->digest, sizeof(digest))) goto done;
    esp_app_desc_t candidate;
    error = "wrong_project";
    if (esp_ota_get_partition_description(job->target, &candidate) != ESP_OK ||
        strncmp(candidate.project_name, esp_app_get_description()->project_name,
                sizeof(candidate.project_name)) != 0) goto done;
    error = "image_invalid";
    esp_err_t err = esp_ota_end(ota);
    ota = 0; /* esp_ota_end consumes the handle on failure too. */
    if (err != ESP_OK) goto done;
    error = "boot_selection_failed";
    if (esp_ota_set_boot_partition(job->target) == ESP_OK) error = NULL;
done:
    if (ota) esp_ota_abort(ota);
    psa_hash_abort(&hash);
    esp_http_client_cleanup(http);
    return error;
}

static void download(void *arg)
{
    const char *error = install(arg);
    free(arg);
    portENTER_CRITICAL(&state_lock);
    progress.phase = error ? "failed" : "rebooting";
    progress.error = error;
    progress.busy = !error;
    portEXIT_CRITICAL(&state_lock);
    if (error) ESP_LOGW("firmware.update", "Update failed: %s", error);
    if (!error) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    }
    vTaskDelete(NULL);
}

static cmpp_status_t execute(void *ctx, const cmpp_request_t *req, cmpp_result_t *result)
{
    (void)ctx;
    bool paired = false;
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    int64_t size = 0;
    cmpp_value_get_int(cmpp_value_object_get(req->arguments, "size"), &size);
    result->outcome = CMPP_OUTCOME_REJECTED;
    result->effect = CMPP_EFFECT_NO_EFFECT;
    if (device_identity_pairing_complete(&paired) != ESP_OK || !paired) {
        result->error_code = "pairing_required";
        return CMPP_ERR_INVALID_STATE;
    }
    if (!next || next == esp_ota_get_running_partition() || next->size < size) {
        result->error_code = "slot_unavailable";
        return CMPP_ERR_INVALID_STATE;
    }
    portENTER_CRITICAL(&state_lock);
    bool busy = progress.busy;
    portEXIT_CRITICAL(&state_lock);
    if (busy) {
        result->error_code = "update_in_progress";
        return CMPP_ERR_CONFLICT;
    }
    if (!req->dry_run) {
        update_job_t *job = calloc(1, sizeof(*job));
        if (!job) {
            result->error_code = "out_of_memory";
            return CMPP_ERR_NO_MEMORY;
        }
        job->target = next;
        job->size = size;
        const char *sha = cmpp_value_get_string(cmpp_value_object_get(req->arguments, "sha256"));
        for (size_t i = 0; i < sizeof(job->digest); ++i)
            job->digest[i] = (hex_digit(sha[2*i]) << 4) | hex_digit(sha[2*i+1]);
        strlcpy(job->url, cmpp_value_get_string(cmpp_value_object_get(req->arguments, "url")), sizeof(job->url));
        portENTER_CRITICAL(&state_lock);
        progress = (update_state_t){.phase = "downloading", .size = size, .busy = true};
        portEXIT_CRITICAL(&state_lock);
        if (xTaskCreate(download, "fw_download", 10240, job, 4, NULL) != pdPASS) {
            free(job);
            portENTER_CRITICAL(&state_lock);
            progress = (update_state_t){.phase = "failed", .error = "out_of_memory"};
            portEXIT_CRITICAL(&state_lock);
            result->error_code = "out_of_memory";
            return CMPP_ERR_NO_MEMORY;
        }
        result->effect = CMPP_EFFECT_COMMITTED;
    }
    result->outcome = CMPP_OUTCOME_COMPLETED;
    return CMPP_OK;
}

static cmpp_status_t observe(void *ctx, cmpp_value_t *state)
{
    (void)ctx;
    portENTER_CRITICAL(&state_lock);
    update_state_t snapshot = progress;
    portEXIT_CRITICAL(&state_lock);
    /* The runtime serializes observations and clones their values before unlock. */
    static cmpp_value_t values[5];
    static const cmpp_object_entry_t entries[] = {
        {"current_version", &values[0]}, {"phase", &values[1]}, {"bytes_received", &values[2]},
        {"size", &values[3]}, {"error", &values[4]},
    };
    values[0] = (cmpp_value_t){.type = CMPP_VALUE_STRING, .as.string = esp_app_get_description()->version};
    values[1] = (cmpp_value_t){.type = CMPP_VALUE_STRING, .as.string = snapshot.phase};
    values[2] = (cmpp_value_t){.type = CMPP_VALUE_INT, .as.integer = snapshot.received};
    values[3] = (cmpp_value_t){.type = CMPP_VALUE_INT, .as.integer = snapshot.size};
    values[4] = (cmpp_value_t){.type = snapshot.error ? CMPP_VALUE_STRING : CMPP_VALUE_NULL,
                               .as.string = snapshot.error};
    *state = (cmpp_value_t){.type = CMPP_VALUE_OBJECT, .as.object = {entries, 5}};
    return CMPP_OK;
}

esp_err_t firmware_update_register(cmpp_runtime_t *runtime)
{
    static const char *const commands[] = {"firmware.update.start"};
    static const cmpp_capability_descriptor_t descriptor = {
        .capability_id = "firmware.update", .display_name = "Firmware update",
        .version = "1.0.0", .description = "Download a verified application into the inactive OTA slot",
        .arguments_schema_json =
            "{\"type\":\"object\",\"additionalProperties\":false,\"required\":[\"url\",\"sha256\",\"size\"],"
            "\"properties\":{\"url\":{\"type\":\"string\",\"pattern\":\"^https?://\",\"maxLength\":512},"
            "\"sha256\":{\"type\":\"string\",\"pattern\":\"^[0-9a-fA-F]{64}$\"},"
            "\"size\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":2031616}}}",
        .state_schema_json =
            "{\"type\":\"object\",\"required\":[\"current_version\",\"phase\",\"bytes_received\",\"size\",\"error\"],"
            "\"properties\":{\"current_version\":{\"type\":\"string\"},\"phase\":{\"type\":\"string\"},"
            "\"bytes_received\":{\"type\":\"integer\"},\"size\":{\"type\":\"integer\"},"
            "\"error\":{\"type\":[\"string\",\"null\"]}}}",
        .command_types = commands, .command_type_count = 1,
        .allowed_safety_mask = CMPP_SAFETY_MASK(CMPP_SAFETY_IRREVERSIBLE),
        .requires_ack = true, .supports_dry_run = true,
    };
    static const cmpp_capability_ops_t ops = {.validate = validate, .execute = execute, .observe = observe};
    return cmpp_runtime_register_capability(runtime, &descriptor, &ops, NULL) == CMPP_OK ? ESP_OK : ESP_FAIL;
}
