#include "src/Application/Application.hpp"

#include <cstdio>
#include <memory>

#include "sdkconfig.h"

#include "src/Config/FactoryReset.hpp"
#include "src/Config/DeviceHostname.hpp"
#include "src/Config/UserConfigStore.hpp"
#include "src/Connectors/ConnectorManager.hpp"
#include "src/Connectors/Matter/MatterConnector.hpp"
#include "src/Connectors/Mqtt/HomeAssistantMqttConnector.hpp"
#include "src/Connectors/Web/RuntimeHttpConnector.hpp"
#include "src/Http/CaptivePortal.hpp"
#include "src/Modules/ModuleFactory.hpp"
#include "src/Product/ProductDefinition.hpp"
#include "src/Profiles/ProfileRepository.hpp"
#include "src/Runtime/RuntimeController.hpp"
#include "src/Logging/LogBuffer.hpp"
#include "src/Schedule/ScheduleService.hpp"
#include "src/Update/UpdateService.hpp"
#include "src/Wifi/WiFiService.hpp"

extern "C" {
#include "esp_log.h"
#include "esp_core_dump.h"
#include "esp_app_desc.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
}

namespace opencomfort {
namespace {
constexpr const char* kTag = "Application";

// Returning from run() would leave the device on Wi-Fi with no web page and no log of
// why. Restart instead; an OTA image that fails here is not yet confirmed, so the
// bootloader goes back to the previous firmware.
[[noreturn]] void restartAfter(const char* failure)
{
    ESP_LOGE(kTag, "%s; restarting in 30 s", failure);
    vTaskDelay(pdMS_TO_TICKS(30000));
    esp_restart();
    while (true) vTaskDelay(portMAX_DELAY);
}

const char* resetReasonName(esp_reset_reason_t reason)
{
    switch (reason) {
        case ESP_RST_POWERON: return "power on";
        case ESP_RST_SW: return "restart";
        case ESP_RST_PANIC: return "crash (panic)";
        case ESP_RST_INT_WDT: return "interrupt watchdog";
        case ESP_RST_TASK_WDT: return "task watchdog";
        case ESP_RST_WDT: return "watchdog";
        case ESP_RST_BROWNOUT: return "brownout (power dip)";
        case ESP_RST_DEEPSLEEP: return "deep sleep";
        case ESP_RST_EXT: return "reset pin";
        default: return "unknown";
    }
}
}

#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH
// A panic stores a core dump in flash; put its summary in the log (Settings > Logs) and
// erase it. Decode the addresses with the release's ELF:
//   xtensa-esp32s3-elf-addr2line -pfiaC -e OpenComfort.elf <addresses>
static void logStoredCrash()
{
    if (esp_core_dump_image_check() != ESP_OK) return;  // none stored
    esp_core_dump_summary_t summary{};
    if (esp_core_dump_get_summary(&summary) == ESP_OK) {
        ESP_LOGE(kTag, "Crash in task %s at 0x%08lx (cause %lu, address 0x%08lx), app %.8s",
                 summary.exc_task, static_cast<unsigned long>(summary.exc_pc),
                 static_cast<unsigned long>(summary.ex_info.exc_cause),
                 static_cast<unsigned long>(summary.ex_info.exc_vaddr),
                 reinterpret_cast<const char*>(summary.app_elf_sha256));
        const esp_core_dump_bt_info_t& bt = summary.exc_bt_info;
        const uint32_t depth = bt.depth < 16 ? bt.depth : 16;
        // Eight addresses per line: a log line holds 111 characters.
        for (uint32_t start = 0; start < depth; start += 8) {
            char line[8 * 11 + 1] = {};
            size_t used = 0;
            for (uint32_t i = start; i < depth && i < start + 8; ++i) {
                used += static_cast<size_t>(std::snprintf(line + used, sizeof(line) - used, " 0x%08lx",
                                                          static_cast<unsigned long>(bt.bt[i])));
            }
            ESP_LOGE(kTag, "Backtrace%s:%s", bt.corrupted ? " (corrupted)" : "", line);
        }
    } else {
        ESP_LOGE(kTag, "A crash was stored but could not be read");
    }
    (void)esp_core_dump_image_erase();
}
#endif

void Application::run()
{
    LogBuffer::install();  // first, so the portal's log shows the whole boot
    {
        const esp_reset_reason_t reason = esp_reset_reason();
        const bool unexpected = reason != ESP_RST_POWERON && reason != ESP_RST_SW;
        ESP_LOG_LEVEL(unexpected ? ESP_LOG_ERROR : ESP_LOG_INFO, kTag, "Started after %s; firmware %s",
                      resetReasonName(reason), esp_app_get_description()->version);
    }
#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH
    logStoredCrash();
#endif
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    } else {
        ESP_ERROR_CHECK(err);
    }

    if (!UserConfigStore::init()) {
        restartAfter("User config store init failed");
    }

    // Without it no AC profile loads and the module bootstrap below restarts; logged first so
    // the cause shows in Logs instead of an abort loop.
    if (const esp_err_t spiffs = ProfileRepository::initSpiffs(); spiffs != ESP_OK) {
        ESP_LOGE(kTag, "Profile storage unavailable: %s", esp_err_to_name(spiffs));
    }

    const ProductDefinition& product = currentProduct();
    ESP_LOGI(kTag, "Product=%s module=%s board=%s", product.productId, toString(product.module),
             product.board != nullptr ? product.board->revision : "unknown");

    // Before anything else uses the configuration: 5 quick power-ons wipe it.
    if (FactoryReset::checkPowerCycles()) {
        return;
    }

    if (product.board != nullptr) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(FactoryReset::init(product.board->factoryResetPin));
        // Hold BOOT/reset pin at power-on to wipe config and re-enter portal.
        if (FactoryReset::checkAndPerform(CONFIG_OPENCOMFORT_FACTORY_RESET_HOLD_MS)) {
            return;
        }
    }

    ConfigLoadResult loaded = UserConfigStore::load();
    UserConfig config = loaded.config;
    // Turn off integrations this build lacks (after switching variant) and, as older
    // firmware allowed both, keep Home Assistant over Matter. Setup is not needed for that.
    if (loaded.status == ConfigStatus::Ok || loaded.status == ConfigStatus::MigrationRequired) {
        ConnectorConfig& c = config.connectors;
        const ConnectorConfig before = c;
        if (c.mqttEnabled && !product.supportsMqtt) c.mqttEnabled = false;
        if (c.matterEnabled && !product.supportsMatter) c.matterEnabled = false;
        if (c.mqttEnabled && c.matterEnabled) c.matterEnabled = false;
        if (loaded.status == ConfigStatus::Ok && (before.mqttEnabled != c.mqttEnabled || before.matterEnabled != c.matterEnabled) &&
            UserConfigStore::save(config) == ConfigStatus::Ok) {
            ESP_LOGW(kTag, "Integration settings adjusted to this firmware variant");
        }
    }
    if (loaded.status == ConfigStatus::MigrationRequired &&
        UserConfigStore::validate(config, product) == ConfigStatus::Ok) {
        loaded.status = UserConfigStore::save(config);
        if (loaded.status == ConfigStatus::Ok) {
            ESP_LOGI(kTag, "Migrated user configuration to schema %u",
                     static_cast<unsigned>(kUserConfigSchemaVersion));
        }
    }
    bool needsProvisioning =
        (loaded.status != ConfigStatus::Ok) ||
        (UserConfigStore::validate(config, product) != ConfigStatus::Ok);

    if (needsProvisioning) {
        // Reaching setup means this image boots; keep it after an OTA update.
        (void)esp_ota_mark_app_valid_cancel_rollback();
        ESP_LOGW(kTag, "Provisioning required (config status=%s)", toString(loaded.status));
        CaptivePortal portal(product);
        if (!portal.run(config)) {
            restartAfter("Captive portal failed");
        }
        ESP_LOGI(kTag, "Provisioning complete, restarting");
        esp_restart();
        return;
    }

    if (WiFiService::init() != ESP_OK) {
        restartAfter("Wi-Fi init failed");
    }
    char hostname[kMaxHostnameLen + 1] = "opencomfort";
    ESP_ERROR_CHECK_WITHOUT_ABORT(resolveDeviceHostname(config, hostname, sizeof(hostname)));
    ESP_ERROR_CHECK_WITHOUT_ABORT(WiFiService::setStationHostname(hostname));
    err = WiFiService::startStationFromStorage(20000);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "STA connect failed at boot: %s", esp_err_to_name(err));
    } else {
        (void)ProfileRepository::refreshRemoteCatalog(product);
    }
    // SNTP keeps retrying, so this also works when Wi-Fi comes up later.
    ScheduleService::instance().begin();
    UpdateService::instance().begin();

    std::unique_ptr<IModule> module = ModuleFactory::create(product, config);
    if (!module) {
        restartAfter("Module factory failed");
    }

    module->bootstrap();
    if (!module->isBooted()) {
        restartAfter("Module bootstrap failed");
    }

    RuntimeController runtime(*module);
    if (!runtime.init()) {
        restartAfter("Runtime controller init failed");
    }

    ConnectorManager connectors;
    auto web = std::make_unique<RuntimeHttpConnector>(runtime, product);
    web->setConnectorManager(&connectors);
    bool registered = connectors.add(std::move(web));
#if CONFIG_OPENCOMFORT_ENABLE_MQTT
    registered = registered && connectors.add(std::make_unique<HomeAssistantMqttConnector>(runtime));
#endif
    registered = registered && connectors.add(std::make_unique<MatterConnector>(runtime));
    if (!registered) {
        restartAfter("Connector registration failed");
    }
    err = connectors.start(config);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "One or more connectors started degraded: %s", esp_err_to_name(err));
    }

    // Wi-Fi, module and connectors are up: confirm an OTA image so the bootloader keeps it.
    // An image that crashes before this point is rolled back on the next boot.
    (void)esp_ota_mark_app_valid_cancel_rollback();
    // Main task stack left after boot; warns well before an overflow would.
    const UBaseType_t stackFree = uxTaskGetStackHighWaterMark(nullptr);
    if (stackFree < 1536) {
        ESP_LOGW(kTag, "Main task stack low: %u bytes free", static_cast<unsigned>(stackFree));
    } else {
        ESP_LOGI(kTag, "Main task stack: %u bytes free", static_cast<unsigned>(stackFree));
    }
    // Without the home Wi-Fi the device would be unreachable: after a minute offline open the
    // setup network, so the runtime page (logs, Wi-Fi change) works at http://192.168.4.1.
    constexpr TickType_t kFallbackApAfter = pdMS_TO_TICKS(60000);
    TickType_t offlineSince = xTaskGetTickCount();
    bool fallbackAp = false;
    char apSsid[32] = {};
    WiFiService::softApSsid(apSsid, sizeof(apSsid));
    ESP_LOGI(kTag, "Entering module run loop");
    TickType_t nextResetPoll = xTaskGetTickCount();
    const uint32_t resetHoldMs = CONFIG_OPENCOMFORT_FACTORY_RESET_HOLD_MS;
    while (true) {
        runtime.process();
        connectors.tick();
        ScheduleService::instance().tick(runtime);
        UpdateService::instance().tick(WiFiService::isStationConnected());
        const TickType_t now = xTaskGetTickCount();
        if (static_cast<int32_t>(now - nextResetPoll) >= 0) {  // wrap-safe
            nextResetPoll = now + pdMS_TO_TICKS(1000);
            if (WiFiService::isStationConnected()) {
                offlineSince = now;
                if (fallbackAp && WiFiService::stopSoftAp() == ESP_OK) {
                    fallbackAp = false;
                    ESP_LOGI(kTag, "Wi-Fi back; fallback network %s closed", apSsid);
                }
            } else if (!fallbackAp && now - offlineSince >= kFallbackApAfter) {
                const esp_err_t apErr = WiFiService::startSoftAp(apSsid, product.portalApPassword);
                fallbackAp = apErr == ESP_OK;
                if (fallbackAp) {
                    ESP_LOGW(kTag, "No Wi-Fi for 60 s; open http://192.168.4.1 on network %s", apSsid);
                } else {
                    ESP_LOGE(kTag, "Fallback network failed: %s", esp_err_to_name(apErr));
                    offlineSince = now;  // try again in a minute
                }
            }
            if (FactoryReset::checkAndPerform(resetHoldMs)) {
                return;
            }
        }
    }
}

}  // namespace opencomfort
