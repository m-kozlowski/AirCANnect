#pragma once

#include <Arduino.h>
#include <stdint.h>

#include "action_schedule.h"
#include "app_config_schema.h"
#include "as11_transport.h"
#include "board.h"
#include "button_binding_config.h"
#include "debug_log.h"
#include "display_config.h"
#include "oximetry_types.h"
#include "softap_mode.h"
#include "wireguard_config.h"

namespace aircannect {

class AppConfigFieldWriter;
class ConfigService;

struct AppConfigData {
    uint32_t schema_version = AC_CONFIG_SCHEMA_VERSION;
    bool onboarding_complete = false;

    String hostname = AC_HOSTNAME;
    String ui_language = "auto";

    As11Transport as11_transport = default_as11_transport();
    String as11_ble_address;
    String as11_ble_client_id;
    String as11_ble_master_key;
    String as11_ota_key;
    bool psu_90w_enabled = false;

    bool tcp_bridge_enabled = AC_DEFAULT_TCP_BRIDGE_ENABLED != 0;
    uint16_t tcp_bridge_port = AC_TCP_BRIDGE_PORT;
    bool telnet_console_enabled = AC_DEFAULT_TELNET_CONSOLE_ENABLED != 0;
    uint16_t telnet_console_port = AC_TELNET_CONSOLE_PORT;
    String update_url = AC_DEFAULT_UPDATE_URL;

    String http_user = AC_DEFAULT_HTTP_USER;
    String http_password = AC_DEFAULT_HTTP_PASSWORD;
    String auth_whitelist;

    SoftApMode softap_mode = SoftApMode::Auto;
    String wifi_country = AC_DEFAULT_WIFI_COUNTRY;

    String timezone = AC_DEFAULT_TIMEZONE;
    bool resmed_time_sync_enabled =
        AC_DEFAULT_RESMED_TIME_SYNC_ENABLED != 0;

    bool oximetry_enabled = AC_DEFAULT_OXIMETRY_ENABLED != 0;
    uint16_t oximetry_udp_port = AC_OXIMETRY_UDP_PORT;
    OximetryAdvertiseMode oximetry_advertise_mode =
        OximetryAdvertiseMode::Auto;

    bool alert_leak_enabled = false;
    uint16_t alert_leak_threshold_l_min = 24;
    uint16_t alert_leak_delay_s = 30;
    bool alert_audible_enabled =
        AC_AUDIO_DRIVER != AC_AUDIO_DRIVER_NONE;
    uint16_t alert_audible_volume_percent = 88;

    bool edf_capture_enabled = AC_DEFAULT_EDF_CAPTURE_ENABLED != 0;

    ButtonBindingConfig keybindings;
    ScheduledActions schedule{};
    DisplayOrientation display_orientation =
        DisplayOrientation::BoardDefault;
    bool display_auto_rotate = true;
    uint16_t display_timeout = 0;

    String smb_endpoint;
    String smb_user;
    String smb_password;

    WireguardConfig wireguard;

    String sleephq_client_id;
    String sleephq_client_secret;
    String sleephq_team_id;
    String sleephq_device_id;
    String sleephq_mask_id;
    String sleephq_oximetry_source = "auto";
    String sleephq_oximetry_format = "csv";

    bool syslog_enabled = AC_DEFAULT_SYSLOG_ENABLED != 0;
    String syslog_host;
    uint16_t syslog_port = AC_SYSLOG_PORT;
    bool file_log_enabled = AC_DEFAULT_FILE_LOG_ENABLED != 0;

    log_level_t log_levels[CAT_COUNT] = {
        LOG_INFO,
        LOG_INFO,
        LOG_INFO,
        LOG_INFO,
        LOG_INFO,
        LOG_INFO,
        LOG_INFO,
        LOG_INFO,
        LOG_INFO,
        LOG_INFO,
        LOG_INFO,
        LOG_INFO,
        LOG_INFO,
        LOG_INFO,
        LOG_INFO,
    };
};

class AppConfig {
private:
    friend class AppConfigFieldWriter;
    friend class ConfigService;

    AppConfig() = default;

    bool begin();

    const AppConfigData &data() const { return data_; }

    bool set_onboarding_complete(bool complete);
    bool set_hostname(const String &hostname);
    bool set_ui_language(const String &language);
    bool set_as11_transport(As11Transport transport);
    bool set_as11_ble_credentials(const String &address,
                                  const String &client_id,
                                  const String &master_key);
    bool set_as11_ota_key(const String &key);
    bool set_psu_90w_enabled(bool enabled);
    bool set_tcp_bridge(bool enabled, uint16_t port);
    bool set_softap_mode(SoftApMode mode);
    bool set_wifi_country(const String &country);

    bool set_timezone(const String &timezone);
    bool set_resmed_time_sync(bool enabled);
    bool set_oximetry_enabled(bool enabled);
    bool set_oximetry_udp_port(uint16_t port);
    bool set_oximetry_advertise_mode(OximetryAdvertiseMode mode);
    bool set_alert_leak_enabled(bool enabled);
    bool set_alert_leak_threshold(uint16_t threshold_l_min);
    bool set_alert_leak_delay(uint16_t delay_s);
    bool set_alert_audible_enabled(bool enabled);
    bool set_alert_audible_volume(uint16_t percent);
    bool set_edf_capture_enabled(bool enabled);
    bool set_schedule(size_t slot, const ScheduledAction &rule);
    bool set_keybindings(const ButtonBindingConfig &keybindings);
    bool set_display_orientation(DisplayOrientation orientation);
    bool set_display_auto_rotate(bool enabled);
    bool set_display_timeout(uint16_t seconds);
    bool set_smb_credentials(const String &endpoint,
                             const String &user,
                             const String &password);
    bool set_wireguard(const WireguardConfig &wireguard);
    bool set_sleephq_credentials(const String &client_id,
                                 const String &client_secret,
                                 const String &team_id,
                                 const String &device_id);
    bool set_sleephq_mask_id(const String &mask_id);
    bool set_sleephq_oximetry_source(const String &source);
    bool set_sleephq_oximetry_format(const String &format);

    bool set_http_auth(const String &user, const String &password);
    bool set_auth_whitelist(const String &whitelist);
    bool set_telnet_console(bool enabled, uint16_t port);
    bool set_update_url(const String &url);

    bool set_log_level(log_cat_t cat, log_level_t level);
    bool set_syslog_enabled(bool enabled);
    bool set_syslog_host(const String &host);
    bool set_syslog_port(uint16_t port);
    bool set_file_log(bool enabled);

    void begin_update();
    bool commit_update(const AppConfigData &baseline);

    bool factory_reset();
    void apply_log_config() const;

    bool load();
    bool save() const;
    bool save_changed_fields(const AppConfigData &baseline) const;
    bool mark_dirty(uint32_t dirty);
    void set_defaults();
    bool normalize();

    AppConfigData data_;
    uint32_t pending_dirty_ = 0;
    uint16_t update_depth_ = 0;
};

}  // namespace aircannect
