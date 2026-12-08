#include "app_config.h"

#include <IPAddress.h>
#include <Preferences.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <utility>
#include <vector>

#include "app_config_registry.h"
#include "board_motion.h"
#include "debug_log.h"
#include "oximetry_archive.h"

namespace aircannect {

namespace {

static constexpr const char *CFG_NS = "cfg";
static constexpr const char *KEY_SCHEMA = "schema";

bool valid_hostname_char(char c) {
    return isalnum(static_cast<unsigned char>(c)) || c == '-';
}

bool valid_hostname(const String &hostname) {
    const size_t len = hostname.length();
    if (len == 0 || len > 63) return false;
    if (hostname[0] == '-' || hostname[len - 1] == '-') return false;
    for (size_t i = 0; i < len; ++i) {
        if (!valid_hostname_char(hostname[i])) return false;
    }
    return true;
}

bool valid_timezone(const String &timezone) {
    if (!timezone.length() || timezone.length() > 64) return false;
    for (size_t i = 0; i < timezone.length(); ++i) {
        const unsigned char c = static_cast<unsigned char>(timezone[i]);
        if (c < 0x20 || c >= 0x7F) return false;
    }
    return true;
}

bool valid_alert_leak_threshold(uint16_t threshold_l_min) {
    return threshold_l_min >= 1 && threshold_l_min <= 120;
}

bool valid_alert_leak_delay(uint16_t delay_s) {
    return delay_s <= 3600;
}

bool valid_alert_audible_volume(uint16_t percent) {
    return percent <= 100;
}

bool valid_hex_string(const String &value, size_t length) {
    if (value.length() != length) return false;
    for (size_t i = 0; i < value.length(); ++i) {
        if (!isxdigit(static_cast<unsigned char>(value[i]))) return false;
    }
    return true;
}

bool valid_ble_address(const String &address) {
    if (!address.length()) return true;
    if (address.length() != AC_AS11_BLE_ADDRESS_MAX) return false;
    for (size_t i = 0; i < address.length(); ++i) {
        if (i % 3 == 2) {
            if (address[i] != ':') return false;
        } else if (!isxdigit(static_cast<unsigned char>(address[i]))) {
            return false;
        }
    }
    return true;
}

bool valid_ble_master_key(const String &master_key) {
    return !master_key.length() ||
           valid_hex_string(master_key,
                            AC_AS11_BLE_MASTER_KEY_HEX_LENGTH);
}

bool valid_resmed_ota_key(const String &key) {
    return !key.length() || valid_hex_string(key, 64);
}

const char *printable_ascii_reject_reason(const String &value,
                                          size_t max_len,
                                          const char *too_long,
                                          const char *bad_char) {
    if (value.length() > max_len) return too_long;
    for (size_t i = 0; i < value.length(); ++i) {
        const unsigned char c = static_cast<unsigned char>(value[i]);
        if (c < 0x20 || c >= 0x7F) return bad_char;
    }
    return nullptr;
}

bool valid_ble_client_id(const String &client_id) {
    return printable_ascii_reject_reason(
               client_id, AC_AS11_BLE_CLIENT_ID_MAX, "too_long", "bad_char") ==
           nullptr;
}

bool valid_optional_secret(const String &secret) {
    return printable_ascii_reject_reason(secret, 64, "too_long",
                                         "bad_char") == nullptr;
}

bool starts_with_ignore_case(const String &value, const char *prefix) {
    if (!prefix) return false;
    const size_t prefix_len = strlen(prefix);
    if (value.length() < prefix_len) return false;
    for (size_t i = 0; i < prefix_len; ++i) {
        char a = value[i];
        char b = prefix[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

bool valid_update_url(const String &url) {
    if (!url.length()) return true;
    if (printable_ascii_reject_reason(url, AC_OTA_URL_MAX_LENGTH,
                                      "too_long", "bad_char")) {
        return false;
    }
    return starts_with_ignore_case(url, "http://") ||
           starts_with_ignore_case(url, "https://");
}

bool normalize_smb_endpoint(String &endpoint) {
    endpoint.trim();
    if (!endpoint.length()) return true;

    endpoint.replace('\\', '/');
    if (starts_with_ignore_case(endpoint, "smb://")) {
        endpoint = String("//") + endpoint.substring(6);
    }
    return true;
}

const char *smb_endpoint_reject_reason(const String &endpoint) {
    if (!endpoint.length()) return nullptr;
    if (endpoint.length() > 160) return "endpoint_too_long";
    if (!endpoint.startsWith("//")) return "endpoint_must_be_unc";
    for (size_t i = 0; i < endpoint.length(); ++i) {
        const unsigned char c = static_cast<unsigned char>(endpoint[i]);
        if (c < 0x20 || c >= 0x7F) return "endpoint_bad_char";
        if (c == '\\') return "endpoint_backslash_not_normalized";
    }
    const int host_start = 2;
    const int share_start = endpoint.indexOf('/', host_start);
    if (share_start <= host_start) return "endpoint_missing_host";
    const int share_end = endpoint.indexOf('/', share_start + 1);
    if (share_end == share_start + 1) return "endpoint_missing_share";
    if (share_end < 0 &&
        share_start == static_cast<int>(endpoint.length()) - 1) {
        return "endpoint_missing_share";
    }
    return nullptr;
}

bool valid_smb_endpoint(const String &endpoint) {
    return smb_endpoint_reject_reason(endpoint) == nullptr;
}

const char *smb_user_reject_reason(const String &user) {
    return printable_ascii_reject_reason(user, 64, "user_too_long",
                                         "user_bad_char");
}

bool valid_smb_user(const String &user) {
    return smb_user_reject_reason(user) == nullptr;
}

const char *smb_password_reject_reason(const String &password) {
    return printable_ascii_reject_reason(password, 128,
                                         "password_too_long",
                                         "password_bad_char");
}

bool valid_smb_password(const String &password) {
    return smb_password_reject_reason(password) == nullptr;
}

const char *sleephq_secret_reject_reason(const String &value) {
    if (!value.length()) return nullptr;
    const char *reason = printable_ascii_reject_reason(
        value, 192, "too_long", "bad_char");
    if (!reason) return nullptr;
    return strcmp(reason, "too_long") == 0 ? "sleephq_value_too_long"
                                           : "sleephq_value_bad_char";
}

const char *sleephq_id_reject_reason(const String &value) {
    if (!value.length()) return nullptr;
    if (value.length() > 20) return "sleephq_id_too_long";
    for (size_t i = 0; i < value.length(); ++i) {
        if (!isdigit(static_cast<unsigned char>(value[i]))) {
            return "sleephq_id_bad_char";
        }
    }
    return nullptr;
}

bool valid_log_level(log_level_t level) {
    return level >= LOG_ERROR && level <= LOG_DEBUG;
}

bool valid_syslog_host(const String &host) {
    if (!host.length()) return true;
    IPAddress ip;
    return ip.fromString(host);
}

bool valid_auth_whitelist(const String &whitelist) {
    if (whitelist.length() > 160) return false;
    for (size_t i = 0; i < whitelist.length(); ++i) {
        const unsigned char c = static_cast<unsigned char>(whitelist[i]);
        if (c < 0x20 || c >= 0x7F) return false;
        if (!isdigit(c) && c != '.' && c != '/' && c != '-' && c != ',' &&
            c != '*' && c != ' ') {
            return false;
        }
    }
    return true;
}

bool valid_wifi_country(const String &country) {
    if (country == "01") return true;
    if (country.length() != 2) return false;
    for (size_t i = 0; i < country.length(); ++i) {
        if (!isalpha(static_cast<unsigned char>(country[i]))) return false;
    }
    return true;
}

OximetryAdvertiseMode default_oximetry_advertise_mode() {
    const OximetryAdvertiseMode mode =
        static_cast<OximetryAdvertiseMode>(
            AC_DEFAULT_OXIMETRY_ADVERTISE_MODE);
    if (oximetry_advertise_mode_valid(mode)) return mode;
    return OximetryAdvertiseMode::Auto;
}

void apply_build_defaults(AppConfigData &data) {
    data.oximetry_advertise_mode = default_oximetry_advertise_mode();
    data.display_auto_rotate =
        AC_MOTION_DRIVER != AC_MOTION_DRIVER_NONE;
}

bool put_string(Preferences &prefs, const char *key, const String &value) {
    const size_t written = prefs.putString(key, value);
    return written != 0 || value.length() == 0;
}

template <typename T>
T &config_field_ref(AppConfigData &data,
                    const AppConfigFieldDescriptor &field) {
    auto *base = reinterpret_cast<uint8_t *>(&data);
    return *reinterpret_cast<T *>(base + field.offset);
}

bool assign_enum_field(AppConfigData &data,
                       const AppConfigFieldDescriptor &field,
                       const String &value) {
    switch (field.id) {
        case AppConfigFieldId::SoftApMode: {
            SoftApMode mode = SoftApMode::Auto;
            if (!parse_softap_mode(value, mode)) return false;
            config_field_ref<SoftApMode>(data, field) = mode;
            return true;
        }
        case AppConfigFieldId::As11Transport: {
            As11Transport transport = As11Transport::Can;
            String parsed = value;
            parsed.trim();
            if (!parse_as11_transport(parsed.c_str(), transport)) return false;
            config_field_ref<As11Transport>(data, field) = transport;
            return true;
        }
        case AppConfigFieldId::OximetryAdvertiseMode: {
            OximetryAdvertiseMode mode = OximetryAdvertiseMode::Auto;
            if (!parse_oximetry_advertise_mode(value, mode)) return false;
            config_field_ref<OximetryAdvertiseMode>(data, field) = mode;
            return true;
        }
        case AppConfigFieldId::DisplayOrientation: {
            DisplayOrientation orientation =
                DisplayOrientation::BoardDefault;
            if (!parse_display_orientation(value.c_str(), orientation)) {
                return false;
            }
            config_field_ref<DisplayOrientation>(data, field) = orientation;
            return true;
        }
        case AppConfigFieldId::WireguardMode: {
            WireguardMode mode = WireguardMode::Off;
            if (!parse_wireguard_mode(value, mode)) return false;
            config_field_ref<WireguardMode>(data, field) = mode;
            return true;
        }
        default:
            return false;
    }
}

const char *config_storage_key_for_load(Preferences &prefs,
                                        const AppConfigFieldDescriptor &field,
                                        char *legacy_key,
                                        size_t legacy_key_len) {
    if (field.type != AppConfigFieldType::LogLevel) return field.key;
    if (prefs.isKey(field.key)) return field.key;
    if (field.index < 0 || field.index >= CAT_COUNT) return field.key;
    if (!legacy_key || legacy_key_len == 0) return field.key;

    snprintf(legacy_key, legacy_key_len, "log%d",
             static_cast<int>(field.index));
    if (prefs.isKey(legacy_key)) return legacy_key;
    return field.key;
}

void load_config_field(Preferences &prefs,
                       const AppConfigFieldDescriptor &field,
                       const AppConfigData &defaults,
                       AppConfigData &data) {
    String default_raw;
    if (!app_config_field_get_raw_value(defaults, field, default_raw)) return;

    char legacy_key[8] = {};
    const char *load_key = config_storage_key_for_load(
        prefs, field, legacy_key, sizeof(legacy_key));
    if (!prefs.isKey(load_key)) return;

    const PreferenceType stored_type = prefs.getType(load_key);

    switch (field.type) {
        case AppConfigFieldType::Schedule:
            if (stored_type == PT_STR) {
                const String text = prefs.getString(load_key);
                if (!parse_scheduled_action(text.c_str(), data.schedule[field.index])) {
                    Log::logf(CAT_CONFIG, LOG_WARN, "invalid rule key=%s\n", field.key);
                }
            }
            return;
        case AppConfigFieldType::Bool:
            if (stored_type != PT_U8) return;
            config_field_ref<bool>(data, field) =
                prefs.getBool(load_key, default_raw == "1");
            return;
        case AppConfigFieldType::UInt16:
            if (stored_type != PT_U32) return;
            config_field_ref<uint16_t>(data, field) =
                static_cast<uint16_t>(
                    prefs.getUInt(load_key,
                                  static_cast<uint32_t>(default_raw.toInt())));
            return;
        case AppConfigFieldType::String:
        case AppConfigFieldType::Secret:
            if (stored_type != PT_STR) return;
            config_field_ref<String>(data, field) =
                prefs.getString(load_key, default_raw);
            return;
        case AppConfigFieldType::Enum: {
            if (field.id == AppConfigFieldId::OximetryAdvertiseMode &&
                stored_type == PT_U8) {
                const OximetryAdvertiseMode mode =
                    static_cast<OximetryAdvertiseMode>(
                        prefs.getUChar(
                            load_key,
                            static_cast<uint8_t>(
                                defaults.oximetry_advertise_mode)));
                if (oximetry_advertise_mode_valid(mode)) {
                    config_field_ref<OximetryAdvertiseMode>(data, field) =
                        mode;
                    return;
                }
            }
            if (stored_type != PT_STR) return;
            String value = prefs.getString(load_key, default_raw);
            if (!assign_enum_field(data, field, value)) {
                assign_enum_field(data, field, default_raw);
            }
            return;
        }
        case AppConfigFieldType::LogLevel: {
            if (field.index < 0 || field.index >= CAT_COUNT) return;
            log_level_t level = defaults.log_levels[field.index];
            if (stored_type == PT_U8) {
                level = static_cast<log_level_t>(
                    prefs.getUChar(load_key,
                                   defaults.log_levels[field.index]));
            } else if (stored_type == PT_STR) {
                log_level_t parsed = level;
                if (Log::parse_level(prefs.getString(load_key, default_raw),
                                     parsed)) {
                    level = parsed;
                }
            } else {
                return;
            }
            data.log_levels[field.index] = level;
            return;
        }
        case AppConfigFieldType::Keybindings: {
            if (stored_type != PT_BLOB) return;
            const size_t length = prefs.getBytesLength(load_key);
            std::vector<uint8_t> bytes(length);
            if (length > 0 &&
                prefs.getBytes(load_key, bytes.data(), length) != length) {
                return;
            }

            ButtonBindingConfig loaded;
            const bool valid = button_binding_config_decode(
                bytes.data(), bytes.size(), loaded);
            data.keybindings = std::move(loaded);
            if (!valid) {
                Log::logf(CAT_CONFIG, LOG_WARN,
                          "keybindings blob state=%s; using board defaults\n",
                          button_binding_blob_state_name(
                              data.keybindings.state));
            }
            return;
        }
    }
}

bool save_config_field(Preferences &prefs,
                       const AppConfigFieldDescriptor &field,
                       const AppConfigData &data) {
    String raw;
    if (!app_config_field_get_raw_value(data, field, raw)) return false;

    switch (field.type) {
        case AppConfigFieldType::Bool:
            return prefs.putBool(field.key, raw == "1") != 0;
        case AppConfigFieldType::UInt16:
            return prefs.putUInt(field.key,
                                 static_cast<uint32_t>(raw.toInt())) != 0;
        case AppConfigFieldType::String:
        case AppConfigFieldType::Secret:
        case AppConfigFieldType::Enum:
        case AppConfigFieldType::LogLevel:
        case AppConfigFieldType::Schedule:
            return put_string(prefs, field.key, raw);
        case AppConfigFieldType::Keybindings: {
            std::vector<uint8_t> bytes;
            if (!button_binding_config_encode(data.keybindings, bytes) ||
                bytes.empty()) {
                return false;
            }
            return prefs.putBytes(field.key, bytes.data(), bytes.size()) ==
                   bytes.size();
        }
    }
    return false;
}

bool save_config(const AppConfigData &data, const AppConfigData *baseline) {
    const AppConfigWriteMode write_mode =
        baseline ? AppConfigWriteMode::ChangedFields
                 : AppConfigWriteMode::Complete;

    Preferences prefs;
    if (!prefs.begin(CFG_NS, false)) {
        Log::logf(CAT_CONFIG, LOG_ERROR, "failed to open NVS RW\n");
        return false;
    }

    bool ok = true;
    if (app_config_write_includes_schema(write_mode,
                                         prefs.isKey(KEY_SCHEMA))) {
        ok = prefs.putUInt(KEY_SCHEMA, data.schema_version) != 0;
    }

    size_t field_count = 0;
    const AppConfigFieldDescriptor *fields = app_config_fields(field_count);
    for (size_t i = 0; i < field_count; ++i) {
        bool changed = true;
        if (baseline) {
            String before;
            String after;

            if (!app_config_field_get_raw_value(
                    *baseline, fields[i], before) ||
                !app_config_field_get_raw_value(data, fields[i], after)) {
                ok = false;
                continue;
            }

            changed = before != after;
        }
        if (!app_config_write_includes_field(write_mode, changed)) continue;

        if (!save_config_field(prefs, fields[i], data)) {
            Log::logf(CAT_CONFIG, LOG_WARN,
                      "failed to persist key=%s\n", fields[i].key);
            ok = false;
        }
    }
    prefs.end();

    if (!ok) {
        Log::logf(CAT_CONFIG, LOG_WARN,
                  "one or more values were not persisted\n");
    }
    return ok;
}

}  // namespace

bool AppConfig::begin() {
    return load();
}

bool AppConfig::load() {
    AppConfigData defaults;
    apply_build_defaults(defaults);

    Preferences prefs;
    if (!prefs.begin(CFG_NS, false)) {
        Log::logf(CAT_CONFIG, LOG_WARN, "failed to open NVS\n");
        return false;
    }

    if (prefs.isKey(KEY_SCHEMA) && prefs.getType(KEY_SCHEMA) != PT_U32) {
        prefs.end();
        Log::logf(CAT_CONFIG, LOG_ERROR,
                  "unsupported config schema storage type\n");
        return false;
    }

    const uint32_t schema = prefs.getUInt(KEY_SCHEMA, 0);
    const AppConfigSchemaMode schema_mode = app_config_schema_mode(schema);
    if (!app_config_schema_loads_known_fields(schema_mode)) {
        prefs.end();
        set_defaults();
        return save();
    }

    const bool onboarding_stored = prefs.isKey(AC_CONFIG_ONBOARDING_KEY);

    data_ = defaults;
    data_.schema_version = schema;
    size_t field_count = 0;
    const AppConfigFieldDescriptor *fields = app_config_fields(field_count);
    for (size_t i = 0; i < field_count; ++i) {
        load_config_field(prefs, fields[i], defaults, data_);
    }
    data_.onboarding_complete = app_config_onboarding_complete(
        schema, onboarding_stored, data_.onboarding_complete);
    prefs.end();

    if (!app_config_schema_allows_automatic_rewrite(schema_mode)) {
        Log::logf(CAT_CONFIG, LOG_WARN,
                  "future schema %lu; loaded known fields without migration\n",
                  static_cast<unsigned long>(schema));
        return true;
    }

    if (!normalize()) return save();
    return true;
}

bool AppConfig::save() const {
    return save_config(data_, nullptr);
}

bool AppConfig::save_changed_fields(const AppConfigData &baseline) const {
    return save_config(data_, &baseline);
}

bool AppConfig::mark_dirty(uint32_t dirty) {
    if (!dirty) return true;
    if (update_depth_ == 0) return false;

    pending_dirty_ |= dirty;
    return true;
}

void AppConfig::begin_update() {
    update_depth_++;
}

bool AppConfig::commit_update(const AppConfigData &baseline) {
    if (update_depth_ > 0) update_depth_--;
    if (update_depth_ > 0) return true;
    if (!pending_dirty_) return true;
    if (!save_changed_fields(baseline)) return false;

    pending_dirty_ = 0;
    return true;
}

void AppConfig::set_defaults() {
    data_ = AppConfigData{};
    apply_build_defaults(data_);
}

bool AppConfig::normalize() {
    AppConfigData defaults;
    apply_build_defaults(defaults);
    bool unchanged = true;
    if (data_.schema_version != AC_CONFIG_SCHEMA_VERSION) {
        data_.schema_version = AC_CONFIG_SCHEMA_VERSION;
        unchanged = false;
    }
    if (!valid_hostname(data_.hostname)) {
        data_.hostname = defaults.hostname;
        unchanged = false;
    }
    if (!as11_transport_supported(data_.as11_transport)) {
        data_.as11_transport = defaults.as11_transport;
        unchanged = false;
    }
    data_.as11_ble_address.trim();
    data_.as11_ble_address.toLowerCase();
    data_.as11_ble_client_id.trim();
    data_.as11_ble_master_key.trim();
    data_.as11_ble_master_key.toLowerCase();
    data_.as11_ota_key.trim();
    data_.as11_ota_key.toUpperCase();
    if (!valid_ble_address(data_.as11_ble_address)) {
        data_.as11_ble_address = "";
        unchanged = false;
    }
    if (!valid_ble_client_id(data_.as11_ble_client_id)) {
        data_.as11_ble_client_id = "";
        unchanged = false;
    }
    if (!valid_ble_master_key(data_.as11_ble_master_key)) {
        data_.as11_ble_master_key = "";
        unchanged = false;
    }
    if (!valid_resmed_ota_key(data_.as11_ota_key)) {
        data_.as11_ota_key = "";
        unchanged = false;
    }
    if (data_.tcp_bridge_port == 0) {
        data_.tcp_bridge_port = defaults.tcp_bridge_port;
        unchanged = false;
    }
    if (!softap_mode_valid(data_.softap_mode)) {
        data_.softap_mode = SoftApMode::Auto;
        unchanged = false;
    }
    if (!valid_wifi_country(data_.wifi_country)) {
        data_.wifi_country = defaults.wifi_country;
        unchanged = false;
    } else {
        data_.wifi_country.toUpperCase();
    }
    if (!valid_timezone(data_.timezone)) {
        data_.timezone = defaults.timezone;
        unchanged = false;
    }
    if (data_.oximetry_udp_port == 0) {
        data_.oximetry_udp_port = defaults.oximetry_udp_port;
        unchanged = false;
    }
    if (!oximetry_advertise_mode_valid(data_.oximetry_advertise_mode)) {
        data_.oximetry_advertise_mode =
            defaults.oximetry_advertise_mode;
        unchanged = false;
    }
    if (!valid_alert_leak_threshold(data_.alert_leak_threshold_l_min)) {
        data_.alert_leak_threshold_l_min =
            defaults.alert_leak_threshold_l_min;
        unchanged = false;
    }
    if (!valid_alert_leak_delay(data_.alert_leak_delay_s)) {
        data_.alert_leak_delay_s = defaults.alert_leak_delay_s;
        unchanged = false;
    }
    if (!valid_alert_audible_volume(
            data_.alert_audible_volume_percent)) {
        data_.alert_audible_volume_percent =
            defaults.alert_audible_volume_percent;
        unchanged = false;
    }
    normalize_smb_endpoint(data_.smb_endpoint);
    data_.smb_user.trim();
    if (!valid_smb_endpoint(data_.smb_endpoint)) {
        data_.smb_endpoint = "";
        unchanged = false;
    }
    if (!valid_smb_user(data_.smb_user)) {
        data_.smb_user = "";
        unchanged = false;
    }
    if (!valid_smb_password(data_.smb_password)) {
        data_.smb_password = "";
        unchanged = false;
    }
    normalize_wireguard_config(data_.wireguard);
    if (wireguard_config_reject_reason(data_.wireguard)) {
        // Keep the stored values for repair but never start a tunnel from
        // a config that no longer validates.
        data_.wireguard.mode = WireguardMode::Off;
        if (wireguard_config_reject_reason(data_.wireguard)) {
            data_.wireguard = defaults.wireguard;
        }
        unchanged = false;
    }
    data_.sleephq_client_id.trim();
    data_.sleephq_client_secret.trim();
    data_.sleephq_team_id.trim();
    data_.sleephq_device_id.trim();
    data_.sleephq_mask_id.trim();
    if (sleephq_secret_reject_reason(data_.sleephq_client_id)) {
        data_.sleephq_client_id = "";
        unchanged = false;
    }
    if (sleephq_secret_reject_reason(data_.sleephq_client_secret)) {
        data_.sleephq_client_secret = "";
        unchanged = false;
    }
    if (sleephq_id_reject_reason(data_.sleephq_team_id)) {
        data_.sleephq_team_id = "";
        unchanged = false;
    }
    if (sleephq_id_reject_reason(data_.sleephq_device_id)) {
        data_.sleephq_device_id = "";
        unchanged = false;
    }
    if (sleephq_id_reject_reason(data_.sleephq_mask_id)) {
        data_.sleephq_mask_id = "";
        unchanged = false;
    }
    if (!valid_optional_secret(data_.http_user)) {
        data_.http_user = defaults.http_user;
        unchanged = false;
    }
    if (!valid_optional_secret(data_.http_password)) {
        data_.http_password = defaults.http_password;
        unchanged = false;
    }
    if (!valid_auth_whitelist(data_.auth_whitelist)) {
        data_.auth_whitelist = "";
        unchanged = false;
    }
    if (data_.telnet_console_port == 0) {
        data_.telnet_console_port = defaults.telnet_console_port;
        unchanged = false;
    }
    data_.update_url.trim();
    if (!valid_update_url(data_.update_url)) {
        data_.update_url = defaults.update_url;
        unchanged = false;
    }
    for (int i = 0; i < CAT_COUNT; ++i) {
        if (!valid_log_level(data_.log_levels[i])) {
            data_.log_levels[i] = defaults.log_levels[i];
            unchanged = false;
        }
    }
    data_.syslog_host.trim();
    if (!valid_syslog_host(data_.syslog_host)) {
        data_.syslog_host = "";
        data_.syslog_enabled = false;
        unchanged = false;
    }
    if (data_.syslog_port == 0) {
        data_.syslog_port = defaults.syslog_port;
        unchanged = false;
    }
    if (data_.syslog_enabled && !data_.syslog_host.length()) {
        data_.syslog_enabled = false;
        unchanged = false;
    }
    return unchanged;
}

bool AppConfig::set_onboarding_complete(bool complete) {
    if (data_.onboarding_complete == complete) return true;

    data_.onboarding_complete = complete;
    return mark_dirty(AC_CONFIG_DIRTY_ONBOARDING);
}

bool AppConfig::set_hostname(const String &hostname) {
    String value = hostname;
    value.trim();
    if (!valid_hostname(value)) return false;
    if (data_.hostname == value) return true;
    data_.hostname = value;
    return mark_dirty(AC_CONFIG_DIRTY_HOSTNAME);
}

bool AppConfig::set_ui_language(const String &language) {
    if (!app_config_supported_ui_language(language.c_str())) return false;
    if (data_.ui_language == language) return true;

    data_.ui_language = language;
    return mark_dirty(AC_CONFIG_DIRTY_UI_LANGUAGE);
}

bool AppConfig::set_as11_transport(As11Transport transport) {
    if (!as11_transport_supported(transport)) return false;
    if (data_.as11_transport == transport) return true;

    data_.as11_transport = transport;
    return mark_dirty(AC_CONFIG_DIRTY_AS11_TRANSPORT);
}

bool AppConfig::set_as11_ble_credentials(const String &address,
                                         const String &client_id,
                                         const String &master_key) {
    String parsed_address = address;
    String parsed_client_id = client_id;
    String parsed_master_key = master_key;
    parsed_address.trim();
    parsed_address.toLowerCase();
    parsed_client_id.trim();
    parsed_master_key.trim();
    parsed_master_key.toLowerCase();

    if (!valid_ble_address(parsed_address) ||
        !valid_ble_client_id(parsed_client_id) ||
        !valid_ble_master_key(parsed_master_key)) {
        return false;
    }
    if (data_.as11_ble_address == parsed_address &&
        data_.as11_ble_client_id == parsed_client_id &&
        data_.as11_ble_master_key == parsed_master_key) {
        return true;
    }

    data_.as11_ble_address = parsed_address;
    data_.as11_ble_client_id = parsed_client_id;
    data_.as11_ble_master_key = parsed_master_key;
    return mark_dirty(AC_CONFIG_DIRTY_AS11_TRANSPORT);
}

bool AppConfig::set_as11_ota_key(const String &key) {
    String value = key;
    value.trim();
    value.toUpperCase();
    if (!valid_resmed_ota_key(value)) return false;
    if (data_.as11_ota_key == value) return true;

    data_.as11_ota_key = value;
    return mark_dirty(AC_CONFIG_DIRTY_AS11_OTA_KEY);
}

bool AppConfig::set_psu_90w_enabled(bool enabled) {
    if (data_.psu_90w_enabled == enabled) return true;

    data_.psu_90w_enabled = enabled;
    return mark_dirty(AC_CONFIG_DIRTY_PSU_90W);
}

bool AppConfig::set_tcp_bridge(bool enabled, uint16_t port) {
    if (port == 0) return false;
    if (data_.tcp_bridge_enabled == enabled && data_.tcp_bridge_port == port) {
        return true;
    }
    data_.tcp_bridge_enabled = enabled;
    data_.tcp_bridge_port = port;
    return mark_dirty(AC_CONFIG_DIRTY_TCP);
}

bool AppConfig::set_softap_mode(SoftApMode mode) {
    if (!softap_mode_valid(mode)) return false;
    if (data_.softap_mode == mode) return true;
    data_.softap_mode = mode;
    return mark_dirty(AC_CONFIG_DIRTY_SOFTAP);
}

bool AppConfig::set_wifi_country(const String &country) {
    String value = country;
    value.trim();
    value.toUpperCase();
    if (value == "CLEAR" || value == "OFF" || value == "NONE" ||
        value == "DEFAULT" || value == "WORLDWIDE") {
        value = "01";
    }
    if (!valid_wifi_country(value)) return false;
    if (data_.wifi_country == value) return true;
    data_.wifi_country = value;
    return mark_dirty(AC_CONFIG_DIRTY_WIFI_COUNTRY);
}

bool AppConfig::set_timezone(const String &timezone) {
    String value = timezone;
    value.trim();
    if (!valid_timezone(value)) return false;
    if (data_.timezone == value) return true;
    data_.timezone = value;
    return mark_dirty(AC_CONFIG_DIRTY_TIMEZONE);
}

bool AppConfig::set_resmed_time_sync(bool enabled) {
    if (data_.resmed_time_sync_enabled == enabled) return true;
    data_.resmed_time_sync_enabled = enabled;
    return mark_dirty(AC_CONFIG_DIRTY_RESMED_TIME);
}

bool AppConfig::set_oximetry_enabled(bool enabled) {
    if (data_.oximetry_enabled == enabled) return true;
    data_.oximetry_enabled = enabled;
    return mark_dirty(AC_CONFIG_DIRTY_OXIMETRY);
}

bool AppConfig::set_oximetry_udp_port(uint16_t port) {
    if (port == 0) return false;
    if (data_.oximetry_udp_port == port) return true;
    data_.oximetry_udp_port = port;
    return mark_dirty(AC_CONFIG_DIRTY_OXIMETRY);
}

bool AppConfig::set_oximetry_advertise_mode(
    OximetryAdvertiseMode mode) {
    if (!oximetry_advertise_mode_valid(mode)) return false;
    if (data_.oximetry_advertise_mode == mode) return true;
    data_.oximetry_advertise_mode = mode;
    return mark_dirty(AC_CONFIG_DIRTY_OXIMETRY);
}

bool AppConfig::set_alert_leak_enabled(bool enabled) {
    if (data_.alert_leak_enabled == enabled) return true;

    data_.alert_leak_enabled = enabled;
    return mark_dirty(AC_CONFIG_DIRTY_ALERTS);
}

bool AppConfig::set_alert_leak_threshold(uint16_t threshold_l_min) {
    if (!valid_alert_leak_threshold(threshold_l_min)) return false;
    if (data_.alert_leak_threshold_l_min == threshold_l_min) return true;

    data_.alert_leak_threshold_l_min = threshold_l_min;
    return mark_dirty(AC_CONFIG_DIRTY_ALERTS);
}

bool AppConfig::set_alert_leak_delay(uint16_t delay_s) {
    if (!valid_alert_leak_delay(delay_s)) return false;
    if (data_.alert_leak_delay_s == delay_s) return true;

    data_.alert_leak_delay_s = delay_s;
    return mark_dirty(AC_CONFIG_DIRTY_ALERTS);
}

bool AppConfig::set_alert_audible_enabled(bool enabled) {
    if (data_.alert_audible_enabled == enabled) return true;

    data_.alert_audible_enabled = enabled;
    return mark_dirty(AC_CONFIG_DIRTY_ALERTS);
}

bool AppConfig::set_alert_audible_volume(uint16_t percent) {
    if (!valid_alert_audible_volume(percent)) return false;
    if (data_.alert_audible_volume_percent == percent) return true;

    data_.alert_audible_volume_percent = percent;
    return mark_dirty(AC_CONFIG_DIRTY_ALERTS);
}

bool AppConfig::set_edf_capture_enabled(bool enabled) {
    if (data_.edf_capture_enabled == enabled) return true;
    data_.edf_capture_enabled = enabled;
    return mark_dirty(AC_CONFIG_DIRTY_EDF_CAPTURE);
}

bool AppConfig::set_schedule(size_t slot, const ScheduledAction &rule) {
    if (slot >= data_.schedule.size()) return false;
    if (data_.schedule[slot] == rule) return true;

    data_.schedule[slot] = rule;
    return mark_dirty(AC_CONFIG_DIRTY_SCHEDULE);
}

bool AppConfig::set_keybindings(
    const ButtonBindingConfig &keybindings) {
    if (data_.keybindings == keybindings) return true;

    data_.keybindings = keybindings;
    return mark_dirty(AC_CONFIG_DIRTY_KEYBINDINGS);
}

bool AppConfig::set_display_orientation(
    DisplayOrientation orientation) {
    if (data_.display_orientation == orientation) return true;

    data_.display_orientation = orientation;
    return mark_dirty(AC_CONFIG_DIRTY_DISPLAY);
}

bool AppConfig::set_display_auto_rotate(bool enabled) {
    if (data_.display_auto_rotate == enabled) return true;

    data_.display_auto_rotate = enabled;
    return mark_dirty(AC_CONFIG_DIRTY_DISPLAY);
}

bool AppConfig::set_display_timeout(uint16_t seconds) {
    if (data_.display_timeout == seconds) return true;

    data_.display_timeout = seconds;
    return mark_dirty(AC_CONFIG_DIRTY_DISPLAY);
}

bool AppConfig::set_smb_credentials(const String &endpoint,
                                    const String &user,
                                    const String &password) {
    String parsed_endpoint = endpoint;
    String parsed_user = user;
    String parsed_password = password;
    normalize_smb_endpoint(parsed_endpoint);
    parsed_user.trim();
    const char *reject_reason = smb_endpoint_reject_reason(parsed_endpoint);
    if (!reject_reason) reject_reason = smb_user_reject_reason(parsed_user);
    if (!reject_reason) {
        reject_reason = smb_password_reject_reason(parsed_password);
    }
    if (reject_reason) {
        Log::logf(CAT_CONFIG,
                  LOG_WARN,
                  "rejected smb config reason=%s endpoint=%s user_set=%u "
                  "password_set=%u\n",
                  reject_reason,
                  parsed_endpoint.length() ? parsed_endpoint.c_str() : "<empty>",
                  parsed_user.length() ? 1u : 0u,
                  parsed_password.length() ? 1u : 0u);
        return false;
    }
    if (data_.smb_endpoint == parsed_endpoint &&
        data_.smb_user == parsed_user &&
        data_.smb_password == parsed_password) {
        return true;
    }
    data_.smb_endpoint = parsed_endpoint;
    data_.smb_user = parsed_user;
    data_.smb_password = parsed_password;
    Log::logf(CAT_CONFIG,
              LOG_INFO,
              "updated smb config endpoint=%s user_set=%u password_set=%u\n",
              data_.smb_endpoint.length() ? data_.smb_endpoint.c_str()
                                          : "<empty>",
              data_.smb_user.length() ? 1u : 0u,
              data_.smb_password.length() ? 1u : 0u);
    return mark_dirty(AC_CONFIG_DIRTY_SMB_SYNC);
}

bool AppConfig::set_wireguard(const WireguardConfig &wireguard) {
    // ConfigService validates the complete candidate at transaction commit.
    WireguardConfig parsed = wireguard;
    normalize_wireguard_config(parsed);

    const WireguardConfig &current = data_.wireguard;
    if (current.mode == parsed.mode &&
        current.home_ssids == parsed.home_ssids &&
        current.address == parsed.address &&
        current.private_key == parsed.private_key &&
        current.peer_public_key == parsed.peer_public_key &&
        current.preshared_key == parsed.preshared_key &&
        current.endpoint == parsed.endpoint &&
        current.keepalive_s == parsed.keepalive_s &&
        current.allowed_ips == parsed.allowed_ips &&
        current.dns == parsed.dns) {
        return true;
    }

    data_.wireguard = parsed;
    return mark_dirty(AC_CONFIG_DIRTY_VPN);
}

bool AppConfig::set_sleephq_mask_id(const String &mask_id) {
    String parsed = mask_id;
    parsed.trim();
    if (sleephq_id_reject_reason(parsed)) return false;
    if (data_.sleephq_mask_id == parsed) return true;

    data_.sleephq_mask_id = parsed;
    return mark_dirty(AC_CONFIG_DIRTY_SLEEPHQ_SYNC);
}

bool AppConfig::set_sleephq_oximetry_source(const String &source) {
    if (source.length() && !oximetry_source_valid(source.c_str())) return false;
    if (source == data_.sleephq_oximetry_source) return true;

    data_.sleephq_oximetry_source = source;
    return mark_dirty(AC_CONFIG_DIRTY_SLEEPHQ_SYNC);
}

bool AppConfig::set_sleephq_oximetry_format(const String &format) {
    if (format != "csv" && format != "bin") return false;
    if (data_.sleephq_oximetry_format == format) return true;

    data_.sleephq_oximetry_format = format;
    return mark_dirty(AC_CONFIG_DIRTY_SLEEPHQ_SYNC);
}

bool AppConfig::set_sleephq_credentials(const String &client_id,
                                        const String &client_secret,
                                        const String &team_id,
                                        const String &device_id) {
    String parsed_client_id = client_id;
    String parsed_client_secret = client_secret;
    String parsed_team_id = team_id;
    String parsed_device_id = device_id;
    parsed_client_id.trim();
    parsed_client_secret.trim();
    parsed_team_id.trim();
    parsed_device_id.trim();

    const char *reject_reason =
        sleephq_secret_reject_reason(parsed_client_id);
    if (!reject_reason) {
        reject_reason = sleephq_secret_reject_reason(parsed_client_secret);
    }
    if (!reject_reason) {
        reject_reason = sleephq_id_reject_reason(parsed_team_id);
    }
    if (!reject_reason) {
        reject_reason = sleephq_id_reject_reason(parsed_device_id);
    }
    if (reject_reason) {
        Log::logf(CAT_CONFIG,
                  LOG_WARN,
                  "rejected sleephq config reason=%s client_id_set=%u "
                  "secret_set=%u team_id_set=%u device_id_set=%u\n",
                  reject_reason,
                  parsed_client_id.length() ? 1u : 0u,
                  parsed_client_secret.length() ? 1u : 0u,
                  parsed_team_id.length() ? 1u : 0u,
                  parsed_device_id.length() ? 1u : 0u);
        return false;
    }

    if (data_.sleephq_client_id == parsed_client_id &&
        data_.sleephq_client_secret == parsed_client_secret &&
        data_.sleephq_team_id == parsed_team_id &&
        data_.sleephq_device_id == parsed_device_id) {
        return true;
    }

    data_.sleephq_client_id = parsed_client_id;
    data_.sleephq_client_secret = parsed_client_secret;
    data_.sleephq_team_id = parsed_team_id;
    data_.sleephq_device_id = parsed_device_id;
    Log::logf(CAT_CONFIG,
              LOG_INFO,
              "updated sleephq config client_id_set=%u secret_set=%u "
              "team_id_set=%u device_id_set=%u\n",
              data_.sleephq_client_id.length() ? 1u : 0u,
              data_.sleephq_client_secret.length() ? 1u : 0u,
              data_.sleephq_team_id.length() ? 1u : 0u,
              data_.sleephq_device_id.length() ? 1u : 0u);
    return mark_dirty(AC_CONFIG_DIRTY_SLEEPHQ_SYNC);
}

bool AppConfig::set_http_auth(const String &user, const String &password) {
    String parsed_user = user;
    String parsed_password = password;
    parsed_user.trim();
    parsed_password.trim();
    if (!valid_optional_secret(parsed_user) ||
        !valid_optional_secret(parsed_password)) {
        return false;
    }
    if (data_.http_user == parsed_user &&
        data_.http_password == parsed_password) {
        return true;
    }
    data_.http_user = parsed_user;
    data_.http_password = parsed_password;
    return mark_dirty(AC_CONFIG_DIRTY_HTTP_AUTH);
}

bool AppConfig::set_auth_whitelist(const String &whitelist) {
    String value = whitelist;
    value.trim();
    String lower = value;
    lower.toLowerCase();
    if (lower == "clear" || lower == "off" || lower == "none") value = "";
    if (!valid_auth_whitelist(value)) return false;
    if (data_.auth_whitelist == value) return true;
    data_.auth_whitelist = value;
    return mark_dirty(AC_CONFIG_DIRTY_AUTH_WHITELIST);
}

bool AppConfig::set_telnet_console(bool enabled, uint16_t port) {
    if (port == 0) return false;
    if (data_.telnet_console_enabled == enabled &&
        data_.telnet_console_port == port) {
        return true;
    }
    data_.telnet_console_enabled = enabled;
    data_.telnet_console_port = port;
    return mark_dirty(AC_CONFIG_DIRTY_TELNET);
}

bool AppConfig::set_update_url(const String &url) {
    String value = url;
    value.trim();
    if (!valid_update_url(value)) return false;
    if (data_.update_url == value) return true;
    data_.update_url = value;
    return mark_dirty(AC_CONFIG_DIRTY_UPDATE_URL);
}

bool AppConfig::set_log_level(log_cat_t cat, log_level_t level) {
    if (cat < 0 || cat >= CAT_COUNT || !valid_log_level(level)) return false;
    if (data_.log_levels[cat] == level) return true;
    data_.log_levels[cat] = level;
    return mark_dirty(AC_CONFIG_DIRTY_LOG_LEVELS);
}

bool AppConfig::set_syslog_enabled(bool enabled) {
    if (data_.syslog_enabled == enabled) return true;

    data_.syslog_enabled = enabled;
    return mark_dirty(AC_CONFIG_DIRTY_SYSLOG);
}

bool AppConfig::set_syslog_host(const String &host) {
    String value = host;
    value.trim();
    if (!valid_syslog_host(value)) return false;
    if (data_.syslog_host == value) return true;

    data_.syslog_host = value;
    return mark_dirty(AC_CONFIG_DIRTY_SYSLOG);
}

bool AppConfig::set_syslog_port(uint16_t port) {
    if (data_.syslog_port == port) return true;

    data_.syslog_port = port;
    return mark_dirty(AC_CONFIG_DIRTY_SYSLOG);
}

bool AppConfig::set_file_log(bool enabled) {
    if (data_.file_log_enabled == enabled) return true;
    data_.file_log_enabled = enabled;
    return mark_dirty(AC_CONFIG_DIRTY_FILE_LOG);
}

bool AppConfig::factory_reset() {
    Preferences prefs;
    bool cleared = false;
    if (prefs.begin(CFG_NS, false)) {
        cleared = prefs.clear();
        prefs.end();
    }
    set_defaults();
    pending_dirty_ = 0;
    update_depth_ = 0;
    return save() && cleared;
}

void AppConfig::apply_log_config() const {
    for (int i = 0; i < CAT_COUNT; ++i) {
        Log::set_cat_level(static_cast<log_cat_t>(i), data_.log_levels[i]);
    }
    Log::configure_syslog(data_.syslog_enabled, data_.syslog_host,
                          data_.syslog_port, data_.hostname);
    Log::configure_filelog(data_.file_log_enabled);
}

}  // namespace aircannect
