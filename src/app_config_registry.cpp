#include "app_config_registry.h"

#include "board_ble.h"
#include "board_audio.h"
#include "board_can.h"
#include "board_button.h"
#include "board_display.h"
#include "board_motion.h"

#if AIRCANNECT_CONFIG_REGISTRY_HAS_ARDUINO
#include "app_config_internal.h"
#endif

#include <array>
#include <string.h>

#if AIRCANNECT_CONFIG_REGISTRY_HAS_ARDUINO
#include "string_util.h"
#endif

namespace aircannect {

namespace {

#include "ui_languages_generated.inc"

template <typename T, size_t N>
constexpr size_t available_count(const T (&entries)[N]) {
    size_t count = 0;
    for (const auto &entry : entries) {
        if (entry.available) ++count;
    }
    return count;
}

template <size_t Count, typename T, size_t N>
constexpr std::array<T, Count> available_entries(const T (&entries)[N]) {
    std::array<T, Count> result{};
    size_t index = 0;
    for (const auto &entry : entries) {
        if (entry.available) result[index++] = entry;
    }
    return result;
}

enum ConfigLogCategoryIndex : int16_t {
    CONFIG_LOG_GENERAL = 0,
    CONFIG_LOG_CAN = 1,
    CONFIG_LOG_RPC = 2,
    CONFIG_LOG_TCP = 3,
    CONFIG_LOG_CLI = 4,
    CONFIG_LOG_WIFI = 5,
    CONFIG_LOG_STREAM = 6,
    CONFIG_LOG_OTA = 7,
    CONFIG_LOG_OXI = 8,
    CONFIG_LOG_STORAGE = 9,
    CONFIG_LOG_EXPORT = 10,
    CONFIG_LOG_REPORT = 11,
    CONFIG_LOG_EDF = 12,
    CONFIG_LOG_CONFIG = 13,
    CONFIG_LOG_BLE = 14,
    CONFIG_LOG_COUNT = 15,
};

#if AIRCANNECT_CONFIG_REGISTRY_HAS_ARDUINO
static_assert(static_cast<int>(CONFIG_LOG_COUNT) == static_cast<int>(CAT_COUNT),
              "update log category config descriptors");
static_assert(static_cast<int>(CONFIG_LOG_GENERAL) ==
                  static_cast<int>(CAT_GENERAL),
              "log category order drift");
static_assert(static_cast<int>(CONFIG_LOG_CAN) == static_cast<int>(CAT_CAN),
              "log category order drift");
static_assert(static_cast<int>(CONFIG_LOG_RPC) == static_cast<int>(CAT_RPC),
              "log category order drift");
static_assert(static_cast<int>(CONFIG_LOG_TCP) == static_cast<int>(CAT_TCP),
              "log category order drift");
static_assert(static_cast<int>(CONFIG_LOG_CLI) == static_cast<int>(CAT_CLI),
              "log category order drift");
static_assert(static_cast<int>(CONFIG_LOG_WIFI) == static_cast<int>(CAT_WIFI),
              "log category order drift");
static_assert(static_cast<int>(CONFIG_LOG_STREAM) ==
                  static_cast<int>(CAT_STREAM),
              "log category order drift");
static_assert(static_cast<int>(CONFIG_LOG_OTA) == static_cast<int>(CAT_OTA),
              "log category order drift");
static_assert(static_cast<int>(CONFIG_LOG_OXI) == static_cast<int>(CAT_OXI),
              "log category order drift");
static_assert(static_cast<int>(CONFIG_LOG_STORAGE) ==
                  static_cast<int>(CAT_STORAGE),
              "log category order drift");
static_assert(static_cast<int>(CONFIG_LOG_EXPORT) ==
                  static_cast<int>(CAT_EXPORT),
              "log category order drift");
static_assert(static_cast<int>(CONFIG_LOG_REPORT) ==
                  static_cast<int>(CAT_REPORT),
              "log category order drift");
static_assert(static_cast<int>(CONFIG_LOG_EDF) == static_cast<int>(CAT_EDF),
              "log category order drift");
static_assert(static_cast<int>(CONFIG_LOG_CONFIG) ==
                  static_cast<int>(CAT_CONFIG),
              "log category order drift");
static_assert(static_cast<int>(CONFIG_LOG_BLE) == static_cast<int>(CAT_BLE),
              "log category order drift");
#endif

static constexpr AppConfigEnumValue SOFTAP_MODE_VALUES[] = {
    {"auto", "Auto"},
    {"forced", "Forced"},
};

static constexpr AppConfigEnumValue OXIMETRY_ADVERTISE_VALUES[] = {
    {"auto", "Auto"},
    {"manual", "Manual"},
};

static constexpr AppConfigEnumValue AS11_TRANSPORT_VALUES[] = {
    {"can", "CAN", AC_CAN_ENABLED != 0},
    {"ble", "BLE", AC_BLE_ENABLED != 0},
};

static constexpr auto AVAILABLE_AS11_TRANSPORT_VALUES =
    available_entries<available_count(AS11_TRANSPORT_VALUES)>(
        AS11_TRANSPORT_VALUES);

static constexpr AppConfigEnumValue DISPLAY_ORIENTATION_VALUES[] = {
    {"default", "Board default"},
    {"0", "0 degrees"},
    {"90", "90 degrees"},
    {"180", "180 degrees"},
    {"270", "270 degrees"},
};

static constexpr AppConfigEnumValue WIREGUARD_MODE_VALUES[] = {
    {"off", "Off"},
    {"away", "Away from home Wi-Fi"},
    {"always", "Always"},
};

static constexpr AppConfigEnumValue LOG_LEVEL_VALUES[] = {
    {"ERROR", "Error"},
    {"WARN", "Warn"},
    {"INFO", "Info"},
    {"DEBUG", "Debug"},
};

static constexpr AppConfigEnumValue BOOL_VALUES[] = {
    {"on", "On"},
    {"off", "Off"},
};

static constexpr AppConfigEnumValue SLEEPHQ_OXIMETRY_FORMATS[] = {
    {"csv", "CSV"},
    {"bin", "Prefer original BIN"},
};

static constexpr AppConfigFieldFlags PROVISIONABLE =
    AC_CONFIG_FIELD_PROVISIONABLE;
static constexpr AppConfigFieldFlags SECRET_PROVISIONABLE =
    static_cast<AppConfigFieldFlags>(AC_CONFIG_FIELD_SECRET |
                                     AC_CONFIG_FIELD_PROVISIONABLE);
static constexpr AppConfigFieldFlags INTERNAL = AC_CONFIG_FIELD_INTERNAL;
static constexpr AppConfigFieldFlags SECRET_INTERNAL =
    static_cast<AppConfigFieldFlags>(AC_CONFIG_FIELD_SECRET |
                                     AC_CONFIG_FIELD_INTERNAL);

#if AIRCANNECT_CONFIG_REGISTRY_HAS_ARDUINO
#define AC_CFG_OFFSET(member) offsetof(AppConfigData, member)
#else
#define AC_CFG_OFFSET(member) 0
#endif

#define AC_LOG_FIELD(key, order, label, index)                               \
    {key, AppConfigFieldId::LogLevel, AppConfigGroup::Logging, order,        \
     AppConfigFieldType::LogLevel, PROVISIONABLE, AC_CONFIG_DIRTY_LOG_LEVELS,\
     label " log level", label " log category level.", nullptr, 0, index,   \
     AC_CFG_OFFSET(log_levels)}

#define AC_SCHEDULE_FIELD(n)                                                 \
    {"schedule_" #n, AppConfigFieldId::Schedule, AppConfigGroup::Schedule, n, \
     AppConfigFieldType::Schedule, PROVISIONABLE, AC_CONFIG_DIRTY_SCHEDULE,   \
     "Rule " #n, nullptr, nullptr, 0, n - 1, 0}

static constexpr AppConfigFieldDescriptor CONFIG_FIELDS[] = {
    {AC_CONFIG_ONBOARDING_KEY, AppConfigFieldId::OnboardingComplete,
     AppConfigGroup::Device, 0, AppConfigFieldType::Bool,
     PROVISIONABLE,
     AC_CONFIG_DIRTY_ONBOARDING, "Onboarding complete",
     "Show first-run setup when disabled.", nullptr, 0, -1,
     AC_CFG_OFFSET(onboarding_complete)},
    {"host", AppConfigFieldId::Hostname, AppConfigGroup::Device, 10,
     AppConfigFieldType::String, PROVISIONABLE, AC_CONFIG_DIRTY_HOSTNAME,
     "Hostname", "Device hostname.", nullptr, 0, -1,
     AC_CFG_OFFSET(hostname)},
    {"edf_cap", AppConfigFieldId::EdfCaptureEnabled, AppConfigGroup::Device,
     20, AppConfigFieldType::Bool, PROVISIONABLE,
     AC_CONFIG_DIRTY_EDF_CAPTURE, "EDF capture", "Enable EDF capture.",
     nullptr, 0, -1, AC_CFG_OFFSET(edf_capture_enabled)},
    {"ui_language", AppConfigFieldId::UiLanguage, AppConfigGroup::Device,
     30, AppConfigFieldType::String, PROVISIONABLE,
     AC_CONFIG_DIRTY_UI_LANGUAGE, "Web UI language",
     "Language of the web interface. Auto follows each browser's preferences.",
     UI_LANGUAGE_VALUES,
     sizeof(UI_LANGUAGE_VALUES) / sizeof(UI_LANGUAGE_VALUES[0]), -1,
     AC_CFG_OFFSET(ui_language)},

    {"as11_transport", AppConfigFieldId::As11Transport, AppConfigGroup::As11,
     10, AppConfigFieldType::Enum, PROVISIONABLE,
     AC_CONFIG_DIRTY_AS11_TRANSPORT, "Transport",
     "Application RPC transport used to communicate with the AS11.",
     AS11_TRANSPORT_VALUES,
     sizeof(AS11_TRANSPORT_VALUES) / sizeof(AS11_TRANSPORT_VALUES[0]), -1,
     AC_CFG_OFFSET(as11_transport)},
    {"as11_ble_addr", AppConfigFieldId::As11BleAddress,
     AppConfigGroup::As11, 20, AppConfigFieldType::String, INTERNAL,
     AC_CONFIG_DIRTY_AS11_TRANSPORT, "BLE address",
     "Address learned while pairing the AS11.", nullptr, 0, -1,
     AC_CFG_OFFSET(as11_ble_address)},
    {"as11_ble_id", AppConfigFieldId::As11BleClientId,
     AppConfigGroup::As11, 30, AppConfigFieldType::String, INTERNAL,
     AC_CONFIG_DIRTY_AS11_TRANSPORT, "BLE client ID",
     "Client ID issued while pairing the AS11.", nullptr, 0, -1,
     AC_CFG_OFFSET(as11_ble_client_id)},
    {"as11_ble_key", AppConfigFieldId::As11BleMasterKey,
     AppConfigGroup::As11, 40, AppConfigFieldType::Secret,
     SECRET_INTERNAL, AC_CONFIG_DIRTY_AS11_TRANSPORT,
     "BLE pairing key", "Master key issued while pairing the AS11.",
     nullptr, 0, -1, AC_CFG_OFFSET(as11_ble_master_key)},
    {"as11_ota_key", AppConfigFieldId::As11OtaKey,
     AppConfigGroup::As11, 50, AppConfigFieldType::Secret,
     SECRET_PROVISIONABLE, AC_CONFIG_DIRTY_AS11_OTA_KEY,
     "ResMed OTA key",
     "Device-specific key used for authenticated firmware installation.",
     nullptr, 0, -1, AC_CFG_OFFSET(as11_ota_key)},
    {"psu_90w", AppConfigFieldId::Psu90wEnabled, AppConfigGroup::As11,
     60, AppConfigFieldType::Bool, PROVISIONABLE, AC_CONFIG_DIRTY_PSU_90W,
     "Emulate 90 W PSU",
     "For a 90 W AC supply without CAN identification. Do not enable with "
     "a lower-power supply or an existing PSU CAN transmitter.",
     nullptr, 0, -1, AC_CFG_OFFSET(psu_90w_enabled), AC_CAN_ENABLED != 0},

    {"softap_mode", AppConfigFieldId::SoftApMode, AppConfigGroup::Network, 10,
     AppConfigFieldType::Enum, PROVISIONABLE, AC_CONFIG_DIRTY_SOFTAP,
     "SoftAP mode", "Fallback access point mode.", SOFTAP_MODE_VALUES,
     sizeof(SOFTAP_MODE_VALUES) / sizeof(SOFTAP_MODE_VALUES[0]), -1,
     AC_CFG_OFFSET(softap_mode)},
    {"wifi_ctry", AppConfigFieldId::WifiCountry, AppConfigGroup::Network, 20,
     AppConfigFieldType::String, PROVISIONABLE, AC_CONFIG_DIRTY_WIFI_COUNTRY,
     "Wi-Fi country", "Two-letter regulatory country code.", nullptr, 0, -1,
     AC_CFG_OFFSET(wifi_country)},

    {"tcp_en", AppConfigFieldId::TcpEnabled, AppConfigGroup::Access, 10,
     AppConfigFieldType::Bool, PROVISIONABLE, AC_CONFIG_DIRTY_TCP,
     "TCP bridge", "Enable raw TCP AS11 bridge.", nullptr, 0, -1,
     AC_CFG_OFFSET(tcp_bridge_enabled)},
    {"tcp_port", AppConfigFieldId::TcpPort, AppConfigGroup::Access, 20,
     AppConfigFieldType::UInt16, PROVISIONABLE, AC_CONFIG_DIRTY_TCP,
     "TCP bridge port", "Raw TCP AS11 bridge port.", nullptr, 0, -1,
     AC_CFG_OFFSET(tcp_bridge_port)},
    {"telnet_en", AppConfigFieldId::TelnetEnabled, AppConfigGroup::Access, 30,
     AppConfigFieldType::Bool, PROVISIONABLE, AC_CONFIG_DIRTY_TELNET,
     "Telnet console", "Enable telnet management console.", nullptr, 0, -1,
     AC_CFG_OFFSET(telnet_console_enabled)},
    {"telnet_port", AppConfigFieldId::TelnetPort, AppConfigGroup::Access, 40,
     AppConfigFieldType::UInt16, PROVISIONABLE, AC_CONFIG_DIRTY_TELNET,
     "Telnet port", "Telnet management console port.", nullptr, 0, -1,
     AC_CFG_OFFSET(telnet_console_port)},
    {"http_user", AppConfigFieldId::HttpUser, AppConfigGroup::Access, 50,
     AppConfigFieldType::String, PROVISIONABLE, AC_CONFIG_DIRTY_HTTP_AUTH,
     "HTTP user", "HTTP basic-auth username.", nullptr, 0, -1,
     AC_CFG_OFFSET(http_user)},
    {"http_pass", AppConfigFieldId::HttpPassword, AppConfigGroup::Access, 60,
     AppConfigFieldType::Secret, SECRET_PROVISIONABLE,
     AC_CONFIG_DIRTY_HTTP_AUTH, "HTTP password", "HTTP basic-auth password.",
     nullptr, 0, -1, AC_CFG_OFFSET(http_password)},
    {"auth_wl", AppConfigFieldId::AuthWhitelist, AppConfigGroup::Access, 70,
     AppConfigFieldType::String, PROVISIONABLE,
     AC_CONFIG_DIRTY_AUTH_WHITELIST, "HTTP auth whitelist",
     "Comma-separated auth whitelist.", nullptr, 0, -1,
     AC_CFG_OFFSET(auth_whitelist)},

    {"update_url", AppConfigFieldId::UpdateUrl, AppConfigGroup::Ota, 10,
     AppConfigFieldType::String, PROVISIONABLE, AC_CONFIG_DIRTY_UPDATE_URL,
     "Update manifest URL",
     "Manifest used to check for compatible firmware releases.", nullptr, 0,
     -1, AC_CFG_OFFSET(update_url)},

    {"syslog_en", AppConfigFieldId::SyslogEnabled, AppConfigGroup::Logging,
     10, AppConfigFieldType::Bool, PROVISIONABLE, AC_CONFIG_DIRTY_SYSLOG,
     "Syslog", "Enable syslog forwarding.", nullptr, 0, -1,
     AC_CFG_OFFSET(syslog_enabled)},
    {"syslog_host", AppConfigFieldId::SyslogHost, AppConfigGroup::Logging, 20,
     AppConfigFieldType::String, PROVISIONABLE, AC_CONFIG_DIRTY_SYSLOG,
     "Syslog host", "Syslog server IPv4 address.", nullptr, 0, -1,
     AC_CFG_OFFSET(syslog_host)},
    {"syslog_port", AppConfigFieldId::SyslogPort, AppConfigGroup::Logging, 30,
     AppConfigFieldType::UInt16, PROVISIONABLE, AC_CONFIG_DIRTY_SYSLOG,
     "Syslog port", "Syslog UDP port.", nullptr, 0, -1,
     AC_CFG_OFFSET(syslog_port)},
    {"file_log_en", AppConfigFieldId::FileLogEnabled, AppConfigGroup::Logging,
     40, AppConfigFieldType::Bool, PROVISIONABLE, AC_CONFIG_DIRTY_FILE_LOG,
     "File logging", "Enable SD-card file logging.", nullptr, 0, -1,
     AC_CFG_OFFSET(file_log_enabled)},
    AC_LOG_FIELD("log_general", 100, "General", CONFIG_LOG_GENERAL),
    AC_LOG_FIELD("log_can", 101, "CAN", CONFIG_LOG_CAN),
    AC_LOG_FIELD("log_ble", 102, "BLE", CONFIG_LOG_BLE),
    AC_LOG_FIELD("log_rpc", 103, "RPC", CONFIG_LOG_RPC),
    AC_LOG_FIELD("log_tcp", 104, "TCP", CONFIG_LOG_TCP),
    AC_LOG_FIELD("log_cli", 105, "CLI", CONFIG_LOG_CLI),
    AC_LOG_FIELD("log_wifi", 106, "Wi-Fi", CONFIG_LOG_WIFI),
    AC_LOG_FIELD("log_stream", 107, "Stream", CONFIG_LOG_STREAM),
    AC_LOG_FIELD("log_ota", 108, "OTA", CONFIG_LOG_OTA),
    AC_LOG_FIELD("log_oxi", 109, "Oximetry", CONFIG_LOG_OXI),
    AC_LOG_FIELD("log_storage", 110, "Storage", CONFIG_LOG_STORAGE),
    AC_LOG_FIELD("log_export", 111, "Export", CONFIG_LOG_EXPORT),
    AC_LOG_FIELD("log_report", 112, "Report", CONFIG_LOG_REPORT),
    AC_LOG_FIELD("log_edf", 113, "EDF", CONFIG_LOG_EDF),
    AC_LOG_FIELD("log_config", 114, "Config", CONFIG_LOG_CONFIG),

    {"tz", AppConfigFieldId::Timezone, AppConfigGroup::Time, 10,
     AppConfigFieldType::String, PROVISIONABLE, AC_CONFIG_DIRTY_TIMEZONE,
     "Timezone", "POSIX timezone string.", nullptr, 0, -1,
     AC_CFG_OFFSET(timezone)},
    {"resmed_time", AppConfigFieldId::ResMedTimeSync, AppConfigGroup::Time,
     20, AppConfigFieldType::Bool, PROVISIONABLE,
     AC_CONFIG_DIRTY_RESMED_TIME, "ResMed time sync",
     "Synchronize ResMed clock.", nullptr, 0, -1,
     AC_CFG_OFFSET(resmed_time_sync_enabled)},

    {"oxi_en", AppConfigFieldId::OximetryEnabled, AppConfigGroup::Oximetry,
     10, AppConfigFieldType::Bool, PROVISIONABLE, AC_CONFIG_DIRTY_OXIMETRY,
     "Oximetry", "Enable oximetry support.", nullptr, 0, -1,
     AC_CFG_OFFSET(oximetry_enabled)},
    {"oxi_udp", AppConfigFieldId::OximetryUdpPort, AppConfigGroup::Oximetry,
     20, AppConfigFieldType::UInt16, PROVISIONABLE,
     AC_CONFIG_DIRTY_OXIMETRY, "Oximetry UDP port",
     "Oximetry UDP listener port.", nullptr, 0, -1,
     AC_CFG_OFFSET(oximetry_udp_port)},
    {"oxi_adv", AppConfigFieldId::OximetryAdvertiseMode,
     AppConfigGroup::Oximetry, 30, AppConfigFieldType::Enum, PROVISIONABLE,
     AC_CONFIG_DIRTY_OXIMETRY, "BLE advertising",
     "Oximetry BLE advertising mode.", OXIMETRY_ADVERTISE_VALUES,
     sizeof(OXIMETRY_ADVERTISE_VALUES) /
         sizeof(OXIMETRY_ADVERTISE_VALUES[0]),
     -1, AC_CFG_OFFSET(oximetry_advertise_mode)},

    {"alert_leak_en", AppConfigFieldId::AlertLeakEnabled,
     AppConfigGroup::Alerts, 10, AppConfigFieldType::Bool, PROVISIONABLE,
     AC_CONFIG_DIRTY_ALERTS, "High leak alert",
     "Raise an alert during sustained high leak.", nullptr, 0, -1,
     AC_CFG_OFFSET(alert_leak_enabled)},
    {"alert_leak_lpm", AppConfigFieldId::AlertLeakThreshold,
     AppConfigGroup::Alerts, 20, AppConfigFieldType::UInt16, PROVISIONABLE,
     AC_CONFIG_DIRTY_ALERTS, "High leak threshold (L/min)",
     "Leak level that raises the alert.", nullptr, 0, -1,
     AC_CFG_OFFSET(alert_leak_threshold_l_min)},
    {"alert_leak_sec", AppConfigFieldId::AlertLeakDelay,
     AppConfigGroup::Alerts, 30, AppConfigFieldType::UInt16, PROVISIONABLE,
     AC_CONFIG_DIRTY_ALERTS, "High leak delay (seconds)",
     "Time above the threshold before raising the alert.", nullptr, 0, -1,
     AC_CFG_OFFSET(alert_leak_delay_s)},
    {"alert_sound_en", AppConfigFieldId::AlertAudibleEnabled,
     AppConfigGroup::Alerts, 40, AppConfigFieldType::Bool, PROVISIONABLE,
     AC_CONFIG_DIRTY_ALERTS, "Audible alerts",
     "Play active alerts through the local speaker.", nullptr, 0, -1,
     AC_CFG_OFFSET(alert_audible_enabled),
     AC_AUDIO_DRIVER != AC_AUDIO_DRIVER_NONE},
    {"alert_sound_vol", AppConfigFieldId::AlertAudibleVolume,
     AppConfigGroup::Alerts, 50, AppConfigFieldType::UInt16, PROVISIONABLE,
     AC_CONFIG_DIRTY_ALERTS, "Audible alert volume (%)",
     "Speaker volume from 0 to 100 percent.", nullptr, 0, -1,
     AC_CFG_OFFSET(alert_audible_volume_percent),
     AC_AUDIO_DRIVER != AC_AUDIO_DRIVER_NONE},

    {"smb_ep", AppConfigFieldId::SmbEndpoint, AppConfigGroup::Smb, 10,
     AppConfigFieldType::String, PROVISIONABLE, AC_CONFIG_DIRTY_SMB_SYNC,
     "SMB endpoint", "SMB UNC endpoint.", nullptr, 0, -1,
     AC_CFG_OFFSET(smb_endpoint)},
    {"smb_user", AppConfigFieldId::SmbUser, AppConfigGroup::Smb, 20,
     AppConfigFieldType::String, PROVISIONABLE, AC_CONFIG_DIRTY_SMB_SYNC,
     "SMB user", "SMB username.", nullptr, 0, -1,
     AC_CFG_OFFSET(smb_user)},
    {"smb_pass", AppConfigFieldId::SmbPassword, AppConfigGroup::Smb, 30,
     AppConfigFieldType::Secret, SECRET_PROVISIONABLE,
     AC_CONFIG_DIRTY_SMB_SYNC, "SMB password", "SMB password.", nullptr, 0,
     -1, AC_CFG_OFFSET(smb_password)},

    {"shq_id", AppConfigFieldId::SleepHqClientId, AppConfigGroup::SleepHq,
     10, AppConfigFieldType::String, PROVISIONABLE,
     AC_CONFIG_DIRTY_SLEEPHQ_SYNC, "SleepHQ client ID",
     "SleepHQ OAuth client ID.", nullptr, 0, -1,
     AC_CFG_OFFSET(sleephq_client_id)},
    {"shq_secret", AppConfigFieldId::SleepHqClientSecret,
     AppConfigGroup::SleepHq, 20, AppConfigFieldType::Secret,
     SECRET_PROVISIONABLE, AC_CONFIG_DIRTY_SLEEPHQ_SYNC,
     "SleepHQ client secret", "SleepHQ OAuth client secret.", nullptr, 0,
     -1, AC_CFG_OFFSET(sleephq_client_secret)},
    {"shq_team", AppConfigFieldId::SleepHqTeamId, AppConfigGroup::SleepHq,
     30, AppConfigFieldType::String, PROVISIONABLE,
     AC_CONFIG_DIRTY_SLEEPHQ_SYNC, "SleepHQ team ID", "SleepHQ team ID.",
     nullptr, 0, -1, AC_CFG_OFFSET(sleephq_team_id)},
    {"shq_device", AppConfigFieldId::SleepHqDeviceId,
     AppConfigGroup::SleepHq, 40, AppConfigFieldType::String, PROVISIONABLE,
     AC_CONFIG_DIRTY_SLEEPHQ_SYNC, "SleepHQ device ID",
     "SleepHQ device ID.", nullptr, 0, -1,
     AC_CFG_OFFSET(sleephq_device_id)},
    {"shq_mask", AppConfigFieldId::SleepHqMaskId,
     AppConfigGroup::SleepHq, 50, AppConfigFieldType::String, PROVISIONABLE,
     AC_CONFIG_DIRTY_SLEEPHQ_SYNC, "Default mask",
     "SleepHQ mask ID for new post-therapy imports; empty disables it.",
     nullptr, 0, -1, AC_CFG_OFFSET(sleephq_mask_id)},
    {"shq_oxi", AppConfigFieldId::SleepHqOximetrySource,
     AppConfigGroup::SleepHq, 60, AppConfigFieldType::String, PROVISIONABLE,
     AC_CONFIG_DIRTY_SLEEPHQ_SYNC, "Oximetry source",
     "Source for supplemental SleepHQ imports.", nullptr, 0, -1,
     AC_CFG_OFFSET(sleephq_oximetry_source)},
    {"shq_oxi_format", AppConfigFieldId::SleepHqOximetryFormat,
     AppConfigGroup::SleepHq, 70, AppConfigFieldType::String, PROVISIONABLE,
     AC_CONFIG_DIRTY_SLEEPHQ_SYNC, "Oximetry upload format",
     "CSV uses corrected time. BIN keeps the device clock and statistics. In BIN mode, oximeters with recording "
     "downloads enabled send only BIN; other sources use CSV if no BIN is available.",
     SLEEPHQ_OXIMETRY_FORMATS, std::size(SLEEPHQ_OXIMETRY_FORMATS), -1,
     AC_CFG_OFFSET(sleephq_oximetry_format)},

    AC_SCHEDULE_FIELD(1),
    AC_SCHEDULE_FIELD(2),
    AC_SCHEDULE_FIELD(3),
    AC_SCHEDULE_FIELD(4),

    {"keybindings", AppConfigFieldId::Keybindings,
     AppConfigGroup::Keybindings, 10, AppConfigFieldType::Keybindings,
     AC_CONFIG_FIELD_NONE, AC_CONFIG_DIRTY_KEYBINDINGS,
     "Button bindings", "Actions assigned to local buttons.",
     nullptr, 0, -1, AC_CFG_OFFSET(keybindings),
     AC_BUTTON_PROFILE != AC_BUTTON_PROFILE_NONE},

    {"display_orient", AppConfigFieldId::DisplayOrientation,
     AppConfigGroup::Display, 10, AppConfigFieldType::Enum,
     PROVISIONABLE, AC_CONFIG_DIRTY_DISPLAY,
     "Initial orientation", "Display orientation used at startup.",
     DISPLAY_ORIENTATION_VALUES,
     sizeof(DISPLAY_ORIENTATION_VALUES) /
         sizeof(DISPLAY_ORIENTATION_VALUES[0]),
     -1, AC_CFG_OFFSET(display_orientation),
     AC_DISPLAY_DRIVER != AC_DISPLAY_DRIVER_NONE},
    {"display_autorot", AppConfigFieldId::DisplayAutoRotate,
     AppConfigGroup::Display, 20, AppConfigFieldType::Bool,
     PROVISIONABLE, AC_CONFIG_DIRTY_DISPLAY,
     "Automatic rotation", "Rotate the display with the device.",
     nullptr, 0, -1, AC_CFG_OFFSET(display_auto_rotate),
     AC_DISPLAY_DRIVER != AC_DISPLAY_DRIVER_NONE &&
         AC_MOTION_DRIVER != AC_MOTION_DRIVER_NONE},
    {"display_timeout", AppConfigFieldId::DisplayTimeout,
     AppConfigGroup::Display, 30, AppConfigFieldType::UInt16,
     PROVISIONABLE, AC_CONFIG_DIRTY_DISPLAY,
     "Idle timeout (seconds)",
     "Turn off the backlight after inactivity; 0 disables the timeout.",
     nullptr, 0, -1, AC_CFG_OFFSET(display_timeout),
     AC_DISPLAY_DRIVER != AC_DISPLAY_DRIVER_NONE},

    {"wg_mode", AppConfigFieldId::WireguardMode, AppConfigGroup::Vpn, 10,
     AppConfigFieldType::Enum, PROVISIONABLE, AC_CONFIG_DIRTY_VPN,
     "Tunnel mode",
     "When to route traffic through WireGuard. Away keeps the tunnel down "
     "on home Wi-Fi networks.",
     WIREGUARD_MODE_VALUES,
     sizeof(WIREGUARD_MODE_VALUES) / sizeof(WIREGUARD_MODE_VALUES[0]), -1,
     AC_CFG_OFFSET(wireguard.mode)},
    {"wg_home", AppConfigFieldId::WireguardHomeSsids, AppConfigGroup::Vpn,
     20, AppConfigFieldType::String, PROVISIONABLE, AC_CONFIG_DIRTY_VPN,
     "Home Wi-Fi networks",
     "Comma-separated SSIDs where Away mode leaves the tunnel down.",
     nullptr, 0, -1, AC_CFG_OFFSET(wireguard.home_ssids)},
    {"wg_addr", AppConfigFieldId::WireguardAddress, AppConfigGroup::Vpn, 30,
     AppConfigFieldType::String, PROVISIONABLE, AC_CONFIG_DIRTY_VPN,
     "Tunnel address", "IPv4 [Interface] Address.", nullptr, 0, -1,
     AC_CFG_OFFSET(wireguard.address)},
    {"wg_key", AppConfigFieldId::WireguardPrivateKey, AppConfigGroup::Vpn,
     40, AppConfigFieldType::Secret, SECRET_PROVISIONABLE,
     AC_CONFIG_DIRTY_VPN, "Private key", "[Interface] PrivateKey.",
     nullptr, 0, -1, AC_CFG_OFFSET(wireguard.private_key)},
    {"wg_peer", AppConfigFieldId::WireguardPeerPublicKey,
     AppConfigGroup::Vpn, 50, AppConfigFieldType::String, PROVISIONABLE,
     AC_CONFIG_DIRTY_VPN, "Peer public key", "[Peer] PublicKey.", nullptr,
     0, -1, AC_CFG_OFFSET(wireguard.peer_public_key)},
    {"wg_psk", AppConfigFieldId::WireguardPresharedKey, AppConfigGroup::Vpn,
     60, AppConfigFieldType::Secret, SECRET_PROVISIONABLE,
     AC_CONFIG_DIRTY_VPN, "Preshared key",
     "Optional [Peer] PresharedKey.", nullptr, 0, -1,
     AC_CFG_OFFSET(wireguard.preshared_key)},
    {"wg_ep", AppConfigFieldId::WireguardEndpoint, AppConfigGroup::Vpn, 70,
     AppConfigFieldType::String, PROVISIONABLE, AC_CONFIG_DIRTY_VPN,
     "Endpoint", "[Peer] Endpoint as host:port.", nullptr, 0, -1,
     AC_CFG_OFFSET(wireguard.endpoint)},
    {"wg_ka", AppConfigFieldId::WireguardKeepalive, AppConfigGroup::Vpn, 80,
     AppConfigFieldType::UInt16, PROVISIONABLE, AC_CONFIG_DIRTY_VPN,
     "Keepalive (seconds)",
     "Persistent keepalive interval. 0 disables it.", nullptr, 0, -1,
     AC_CFG_OFFSET(wireguard.keepalive_s)},
    {"wg_allowed", AppConfigFieldId::WireguardAllowedIps,
     AppConfigGroup::Vpn, 90, AppConfigFieldType::String, PROVISIONABLE,
     AC_CONFIG_DIRTY_VPN, "Allowed IPs",
     "Up to 7 IPv4 CIDRs routed through the tunnel and accepted from the peer.",
     nullptr, 0, -1,
     AC_CFG_OFFSET(wireguard.allowed_ips)},
    {"wg_dns", AppConfigFieldId::WireguardDns, AppConfigGroup::Vpn, 100,
     AppConfigFieldType::String, PROVISIONABLE, AC_CONFIG_DIRTY_VPN,
     "Tunnel DNS",
     "Optional IPv4 [Interface] DNS used while the tunnel is up. Empty "
     "keeps the Wi-Fi network's DNS.",
     nullptr, 0, -1, AC_CFG_OFFSET(wireguard.dns)},
};

#undef AC_LOG_FIELD
#undef AC_CFG_OFFSET

// Filter at compile time so runtime users keep a contiguous, allocation-free view.
static constexpr auto AVAILABLE_CONFIG_FIELDS = [] {
    auto fields = available_entries<available_count(CONFIG_FIELDS)>(CONFIG_FIELDS);
    for (auto &field : fields) {
        if (field.id == AppConfigFieldId::As11Transport) {
            field.enum_values = AVAILABLE_AS11_TRANSPORT_VALUES.data();
            field.enum_value_count = AVAILABLE_AS11_TRANSPORT_VALUES.size();
        }
    }
    return fields;
}();

}  // namespace

#if AIRCANNECT_CONFIG_REGISTRY_HAS_ARDUINO
namespace {

void set_empty_text(String &out) {
    out = "<empty>";
}

void append_uint(String &out, uint32_t value) {
    char buf[16];
    snprintf(buf, sizeof(buf), "%lu", static_cast<unsigned long>(value));
    out = buf;
}

template <typename T>
const T &config_field_ref(const AppConfigData &cfg,
                          const AppConfigFieldDescriptor &field) {
    const auto *base = reinterpret_cast<const uint8_t *>(&cfg);
    return *reinterpret_cast<const T *>(base + field.offset);
}

bool raw_value(const AppConfigData &cfg,
               const AppConfigFieldDescriptor &field,
               String &out) {
    out = "";
    switch (field.type) {
        case AppConfigFieldType::Schedule:
            out = format_scheduled_action(cfg.schedule[field.index]).c_str();
            return true;
        case AppConfigFieldType::Bool:
            out = config_field_ref<bool>(cfg, field) ? "1" : "0";
            return true;
        case AppConfigFieldType::UInt16:
            append_uint(out, config_field_ref<uint16_t>(cfg, field));
            return true;
        case AppConfigFieldType::String:
        case AppConfigFieldType::Secret:
            out = config_field_ref<String>(cfg, field);
            return true;
        case AppConfigFieldType::Enum:
            switch (field.id) {
                case AppConfigFieldId::SoftApMode:
                    out = softap_mode_name(
                        config_field_ref<SoftApMode>(cfg, field));
                    return true;
                case AppConfigFieldId::As11Transport:
                    out = as11_transport_name(
                        config_field_ref<As11Transport>(cfg, field));
                    return true;
                case AppConfigFieldId::OximetryAdvertiseMode:
                    out = oximetry_advertise_mode_name(
                        config_field_ref<OximetryAdvertiseMode>(cfg, field));
                    return true;
                case AppConfigFieldId::DisplayOrientation:
                    out = display_orientation_name(
                        config_field_ref<DisplayOrientation>(cfg, field));
                    return true;
                case AppConfigFieldId::WireguardMode:
                    out = wireguard_mode_name(
                        config_field_ref<WireguardMode>(cfg, field));
                    return true;
                default:
                    return false;
            }
        case AppConfigFieldType::LogLevel:
            if (field.index < 0 || field.index >= CAT_COUNT) return false;
            out = Log::level_name(cfg.log_levels[field.index]);
            return true;
        case AppConfigFieldType::Keybindings: {
            std::vector<uint8_t> bytes;
            if (!button_binding_config_encode(cfg.keybindings, bytes)) {
                return false;
            }
            static constexpr char HEX_DIGITS[] = "0123456789abcdef";
            out.reserve(bytes.size() * 2);
            for (uint8_t byte : bytes) {
                out += HEX_DIGITS[byte >> 4];
                out += HEX_DIGITS[byte & 0x0f];
            }
            return true;
        }
    }
    return false;
}

}  // namespace

bool AppConfigFieldWriter::set_value(
    AppConfig &config,
    const AppConfigFieldDescriptor &field,
    const String &value,
    bool preserve_secret_sentinel) {
    if (app_config_field_is_secret(field) &&
        value == AC_CONFIG_SECRET_SENTINEL) {
        String current;
        if (raw_value(config.data(), field, current) &&
            app_config_secret_sentinel_should_preserve(
                current.c_str(), value.c_str(), preserve_secret_sentinel)) {
            return true;
        }
    }

    bool parsed_bool = false;
    uint16_t parsed_port = 0;
    const AppConfigData &cfg = config.data();
    switch (field.id) {
        case AppConfigFieldId::OnboardingComplete:
            if (!parse_bool_yesno(value, parsed_bool)) return false;
            return config.set_onboarding_complete(parsed_bool);
        case AppConfigFieldId::Hostname:
            return config.set_hostname(value);
        case AppConfigFieldId::UiLanguage:
            return config.set_ui_language(value);
        case AppConfigFieldId::As11Transport: {
            As11Transport transport = As11Transport::Can;
            String parsed = value;
            parsed.trim();
            if (!parse_as11_transport(parsed.c_str(), transport)) return false;
            return config.set_as11_transport(transport);
        }
        case AppConfigFieldId::As11BleAddress:
            return config.set_as11_ble_credentials(
                value, cfg.as11_ble_client_id, cfg.as11_ble_master_key);
        case AppConfigFieldId::As11BleClientId:
            return config.set_as11_ble_credentials(
                cfg.as11_ble_address, value, cfg.as11_ble_master_key);
        case AppConfigFieldId::As11BleMasterKey:
            return config.set_as11_ble_credentials(
                cfg.as11_ble_address, cfg.as11_ble_client_id, value);
        case AppConfigFieldId::As11OtaKey:
            return config.set_as11_ota_key(value);
        case AppConfigFieldId::Psu90wEnabled:
            if (!parse_bool_yesno(value, parsed_bool)) return false;
            return config.set_psu_90w_enabled(parsed_bool);
        case AppConfigFieldId::TcpEnabled:
            if (!parse_bool_yesno(value, parsed_bool)) return false;
            return config.set_tcp_bridge(parsed_bool, cfg.tcp_bridge_port);
        case AppConfigFieldId::TcpPort:
            if (!parse_port(value, parsed_port)) return false;
            return config.set_tcp_bridge(cfg.tcp_bridge_enabled, parsed_port);
        case AppConfigFieldId::SoftApMode: {
            SoftApMode mode = SoftApMode::Auto;
            if (!parse_softap_mode(value, mode)) return false;
            return config.set_softap_mode(mode);
        }
        case AppConfigFieldId::WifiCountry:
            return config.set_wifi_country(value);
        case AppConfigFieldId::Timezone:
            return config.set_timezone(value);
        case AppConfigFieldId::ResMedTimeSync:
            if (!parse_bool_yesno(value, parsed_bool)) return false;
            return config.set_resmed_time_sync(parsed_bool);
        case AppConfigFieldId::OximetryEnabled:
            if (!parse_bool_yesno(value, parsed_bool)) return false;
            return config.set_oximetry_enabled(parsed_bool);
        case AppConfigFieldId::OximetryUdpPort:
            if (!parse_port(value, parsed_port)) return false;
            return config.set_oximetry_udp_port(parsed_port);
        case AppConfigFieldId::OximetryAdvertiseMode: {
            OximetryAdvertiseMode mode = OximetryAdvertiseMode::Auto;
            if (!parse_oximetry_advertise_mode(value, mode)) return false;
            return config.set_oximetry_advertise_mode(mode);
        }
        case AppConfigFieldId::AlertLeakEnabled:
            if (!parse_bool_yesno(value, parsed_bool)) return false;
            return config.set_alert_leak_enabled(parsed_bool);
        case AppConfigFieldId::AlertLeakThreshold:
            if (!parse_port(value, parsed_port)) return false;
            return config.set_alert_leak_threshold(parsed_port);
        case AppConfigFieldId::AlertLeakDelay:
        case AppConfigFieldId::DisplayTimeout: {
            String parsed = value;
            parsed.trim();
            uint32_t delay_s = 0;
            if (!parse_uint32_decimal(parsed.c_str(), delay_s) ||
                delay_s > UINT16_MAX) {
                return false;
            }
            return field.id == AppConfigFieldId::DisplayTimeout
                ? config.set_display_timeout(static_cast<uint16_t>(delay_s))
                : config.set_alert_leak_delay(static_cast<uint16_t>(delay_s));
        }
        case AppConfigFieldId::AlertAudibleEnabled:
            if (!parse_bool_yesno(value, parsed_bool)) return false;
            return config.set_alert_audible_enabled(parsed_bool);
        case AppConfigFieldId::AlertAudibleVolume: {
            String parsed = value;
            parsed.trim();
            uint32_t percent = 0;
            if (!parse_uint32_decimal(parsed.c_str(), percent) ||
                percent > 100) {
                return false;
            }
            return config.set_alert_audible_volume(
                static_cast<uint16_t>(percent));
        }
        case AppConfigFieldId::EdfCaptureEnabled:
            if (!parse_bool_yesno(value, parsed_bool)) return false;
            return config.set_edf_capture_enabled(parsed_bool);
        case AppConfigFieldId::SmbEndpoint:
            return config.set_smb_credentials(value, cfg.smb_user,
                                              cfg.smb_password);
        case AppConfigFieldId::SmbUser:
            return config.set_smb_credentials(cfg.smb_endpoint, value,
                                              cfg.smb_password);
        case AppConfigFieldId::SmbPassword:
            return config.set_smb_credentials(cfg.smb_endpoint, cfg.smb_user,
                                              value);
        case AppConfigFieldId::SleepHqClientId:
            return config.set_sleephq_credentials(
                value, cfg.sleephq_client_secret, cfg.sleephq_team_id,
                cfg.sleephq_device_id);
        case AppConfigFieldId::SleepHqClientSecret:
            return config.set_sleephq_credentials(
                cfg.sleephq_client_id, value, cfg.sleephq_team_id,
                cfg.sleephq_device_id);
        case AppConfigFieldId::SleepHqTeamId:
            return config.set_sleephq_credentials(
                cfg.sleephq_client_id, cfg.sleephq_client_secret, value,
                cfg.sleephq_device_id);
        case AppConfigFieldId::SleepHqDeviceId:
            return config.set_sleephq_credentials(
                cfg.sleephq_client_id, cfg.sleephq_client_secret,
                cfg.sleephq_team_id, value);
        case AppConfigFieldId::SleepHqMaskId:
            return config.set_sleephq_mask_id(value);
        case AppConfigFieldId::SleepHqOximetrySource:
            return config.set_sleephq_oximetry_source(value);
        case AppConfigFieldId::SleepHqOximetryFormat:
            return config.set_sleephq_oximetry_format(value);
        case AppConfigFieldId::HttpUser:
            return config.set_http_auth(value, cfg.http_password);
        case AppConfigFieldId::HttpPassword:
            return config.set_http_auth(cfg.http_user, value);
        case AppConfigFieldId::AuthWhitelist:
            return config.set_auth_whitelist(value);
        case AppConfigFieldId::TelnetEnabled:
            if (!parse_bool_yesno(value, parsed_bool)) return false;
            return config.set_telnet_console(parsed_bool,
                                             cfg.telnet_console_port);
        case AppConfigFieldId::TelnetPort:
            if (!parse_port(value, parsed_port)) return false;
            return config.set_telnet_console(cfg.telnet_console_enabled,
                                             parsed_port);
        case AppConfigFieldId::UpdateUrl:
            return config.set_update_url(value);
        case AppConfigFieldId::SyslogEnabled:
            if (!parse_bool_yesno(value, parsed_bool)) return false;
            return config.set_syslog_enabled(parsed_bool);
        case AppConfigFieldId::SyslogHost:
            return config.set_syslog_host(value);
        case AppConfigFieldId::SyslogPort:
            if (!parse_port(value, parsed_port)) return false;
            return config.set_syslog_port(parsed_port);
        case AppConfigFieldId::FileLogEnabled:
            if (!parse_bool_yesno(value, parsed_bool)) return false;
            return config.set_file_log(parsed_bool);
        case AppConfigFieldId::LogLevel: {
            if (field.index < 0 || field.index >= CAT_COUNT) return false;
            log_level_t level = LOG_INFO;
            if (!Log::parse_level(value, level)) return false;
            return config.set_log_level(static_cast<log_cat_t>(field.index),
                                        level);
        }
        case AppConfigFieldId::Schedule: {
            ScheduledAction parsed;
            return parse_scheduled_action(value.c_str(), parsed) &&
                   config.set_schedule(field.index, parsed);
        }
        case AppConfigFieldId::Keybindings:
            return false;
        case AppConfigFieldId::DisplayOrientation: {
            DisplayOrientation orientation =
                DisplayOrientation::BoardDefault;
            String parsed = value;
            parsed.trim();
            if (!parse_display_orientation(parsed.c_str(), orientation)) {
                return false;
            }
            return config.set_display_orientation(orientation);
        }
        case AppConfigFieldId::DisplayAutoRotate:
            if (!parse_bool_yesno(value, parsed_bool)) return false;
            return config.set_display_auto_rotate(parsed_bool);
        case AppConfigFieldId::WireguardMode:
        case AppConfigFieldId::WireguardHomeSsids:
        case AppConfigFieldId::WireguardAddress:
        case AppConfigFieldId::WireguardPrivateKey:
        case AppConfigFieldId::WireguardPeerPublicKey:
        case AppConfigFieldId::WireguardPresharedKey:
        case AppConfigFieldId::WireguardEndpoint:
        case AppConfigFieldId::WireguardKeepalive:
        case AppConfigFieldId::WireguardAllowedIps:
        case AppConfigFieldId::WireguardDns: {
            WireguardConfig wireguard = cfg.wireguard;
            switch (field.id) {
                case AppConfigFieldId::WireguardMode:
                    if (!parse_wireguard_mode(value, wireguard.mode)) {
                        return false;
                    }
                    break;
                case AppConfigFieldId::WireguardHomeSsids:
                    wireguard.home_ssids = value;
                    break;
                case AppConfigFieldId::WireguardAddress:
                    wireguard.address = value;
                    break;
                case AppConfigFieldId::WireguardPrivateKey:
                    wireguard.private_key = value;
                    break;
                case AppConfigFieldId::WireguardPeerPublicKey:
                    wireguard.peer_public_key = value;
                    break;
                case AppConfigFieldId::WireguardPresharedKey:
                    wireguard.preshared_key = value;
                    break;
                case AppConfigFieldId::WireguardEndpoint:
                    wireguard.endpoint = value;
                    break;
                case AppConfigFieldId::WireguardKeepalive: {
                    String parsed = value;
                    parsed.trim();
                    uint32_t keepalive_s = 0;
                    if (!parse_uint32_decimal(parsed.c_str(), keepalive_s) ||
                        keepalive_s > UINT16_MAX) {
                        return false;
                    }
                    wireguard.keepalive_s =
                        static_cast<uint16_t>(keepalive_s);
                    break;
                }
                case AppConfigFieldId::WireguardDns:
                    wireguard.dns = value;
                    break;
                default:
                    wireguard.allowed_ips = value;
                    break;
            }
            return config.set_wireguard(wireguard);
        }
    }
    return false;
}
#endif

const AppConfigFieldDescriptor *app_config_all_fields(size_t &count) {
    count = sizeof(CONFIG_FIELDS) / sizeof(CONFIG_FIELDS[0]);
    return CONFIG_FIELDS;
}

const AppConfigFieldDescriptor *app_config_fields(size_t &count) {
    count = AVAILABLE_CONFIG_FIELDS.size();
    return AVAILABLE_CONFIG_FIELDS.data();
}

const char *app_config_supported_ui_language(const char *tag) {
    if (!tag) return nullptr;
    for (const auto &language : UI_LANGUAGE_VALUES) {
        if (strcmp(language.value, tag) == 0) return language.value;
    }
    return nullptr;
}

const AppConfigFieldDescriptor *app_config_find_field(const char *key) {
    if (!key) return nullptr;
    size_t count = 0;
    const AppConfigFieldDescriptor *fields = app_config_fields(count);
    for (size_t i = 0; i < count; ++i) {
        if (strcmp(fields[i].key, key) == 0) return &fields[i];
    }
    return nullptr;
}

const char *app_config_group_id(AppConfigGroup group) {
    switch (group) {
        case AppConfigGroup::Device: return "device";
        case AppConfigGroup::As11: return "as11";
        case AppConfigGroup::Network: return "network";
        case AppConfigGroup::Access: return "access";
        case AppConfigGroup::Ota: return "ota";
        case AppConfigGroup::Logging: return "logging";
        case AppConfigGroup::Time: return "time";
        case AppConfigGroup::Oximetry: return "oximetry";
        case AppConfigGroup::Alerts: return "alerts";
        case AppConfigGroup::Smb: return "smb";
        case AppConfigGroup::SleepHq: return "sleephq";
        case AppConfigGroup::Keybindings: return "keybindings";
        case AppConfigGroup::Display: return "display";
        case AppConfigGroup::Schedule: return "schedule";
        case AppConfigGroup::Vpn: return "vpn";
        case AppConfigGroup::Count: break;
    }
    return "unknown";
}

const char *app_config_group_label(AppConfigGroup group) {
    switch (group) {
        case AppConfigGroup::Device: return "Device";
        case AppConfigGroup::As11: return "AS11 connection";
        case AppConfigGroup::Network: return "Network";
        case AppConfigGroup::Access: return "Access";
        case AppConfigGroup::Ota: return "Updates";
        case AppConfigGroup::Logging: return "Logging";
        case AppConfigGroup::Time: return "Time";
        case AppConfigGroup::Oximetry: return "Oximetry";
        case AppConfigGroup::Alerts: return "Alerts";
        case AppConfigGroup::Smb: return "SMB";
        case AppConfigGroup::SleepHq: return "SleepHQ";
        case AppConfigGroup::Keybindings: return "Buttons";
        case AppConfigGroup::Display: return "Display";
        case AppConfigGroup::Schedule: return "Scheduled actions";
        case AppConfigGroup::Vpn: return "VPN (WireGuard)";
        case AppConfigGroup::Count: break;
    }
    return "Unknown";
}

const char *app_config_field_type_name(AppConfigFieldType type) {
    switch (type) {
        case AppConfigFieldType::Bool: return "bool";
        case AppConfigFieldType::UInt16: return "number";
        case AppConfigFieldType::String: return "text";
        case AppConfigFieldType::Secret: return "password";
        case AppConfigFieldType::Enum:
        case AppConfigFieldType::LogLevel:
            return "enum";
        case AppConfigFieldType::Schedule: return "schedule";
        case AppConfigFieldType::Keybindings:
            return "keybindings";
    }
    return "text";
}

const AppConfigEnumValue *app_config_field_allowed_values(
    const AppConfigFieldDescriptor &field,
    size_t &count) {
    if (field.type == AppConfigFieldType::Bool) {
        count = sizeof(BOOL_VALUES) / sizeof(BOOL_VALUES[0]);
        return BOOL_VALUES;
    }

    if (field.type == AppConfigFieldType::LogLevel) {
        count = sizeof(LOG_LEVEL_VALUES) / sizeof(LOG_LEVEL_VALUES[0]);
        return LOG_LEVEL_VALUES;
    }

    count = field.enum_value_count;
    return field.enum_values;
}

bool app_config_field_is_secret(const AppConfigFieldDescriptor &field) {
    return (field.flags & AC_CONFIG_FIELD_SECRET) != 0 ||
           field.type == AppConfigFieldType::Secret;
}

bool app_config_field_is_user_visible(
    const AppConfigFieldDescriptor &field) {
    return (field.flags & AC_CONFIG_FIELD_INTERNAL) == 0;
}

bool app_config_secret_sentinel_should_preserve(const char *current_value,
                                                const char *incoming_value,
                                                bool keep_secret_sentinel) {
    return keep_secret_sentinel && incoming_value &&
           strcmp(incoming_value, AC_CONFIG_SECRET_SENTINEL) == 0 &&
           current_value && current_value[0] != '\0';
}

#if AIRCANNECT_CONFIG_REGISTRY_HAS_ARDUINO
bool app_config_field_get_raw_value(const AppConfigData &cfg,
                                    const AppConfigFieldDescriptor &field,
                                    String &out) {
    return raw_value(cfg, field, out);
}

bool app_config_field_get_console_value(const AppConfigData &cfg,
                                        const AppConfigFieldDescriptor &field,
                                        String &out) {
    if (app_config_field_is_secret(field)) {
        String raw;
        if (!raw_value(cfg, field, raw)) return false;
        out = raw.length() ? "<set>" : "<empty>";
        return true;
    }

    if (field.type == AppConfigFieldType::Bool) {
        String raw;
        if (!raw_value(cfg, field, raw)) return false;
        out = raw == "1" ? "on" : "off";
        return true;
    }

    if (field.type == AppConfigFieldType::Keybindings) {
        out = button_binding_blob_state_name(cfg.keybindings.state);
        if (cfg.keybindings.state == ButtonBindingBlobState::Valid) {
            out += " (";
            out += static_cast<unsigned>(cfg.keybindings.overrides.size());
            out += " overrides)";
        }
        return true;
    }

    if (!raw_value(cfg, field, out)) return false;
    if (!out.length() && field.type == AppConfigFieldType::String) {
        set_empty_text(out);
    }
    return true;
}

bool AppConfigFieldWriter::set_in_update(
    AppConfig &config,
    const AppConfigFieldDescriptor &field,
    const String &value,
    bool preserve_secret_sentinel,
    AppConfigStoreFieldResult &result) {
    result = {};

    String before;
    if (!raw_value(config.data(), field, before)) return false;
    const uint32_t pending_before = config.pending_dirty_;

    const bool ok = set_value(config, field, value,
                              preserve_secret_sentinel);
    if (!ok) return false;

    String after;
    if (!raw_value(config.data(), field, after)) return false;

    result.accepted = true;
    result.changed = before != after ||
                     ((config.pending_dirty_ & field.dirty) != 0 &&
                      (pending_before & field.dirty) == 0);
    result.dirty = result.changed ? field.dirty : 0;
    return true;
}
#endif

}  // namespace aircannect
