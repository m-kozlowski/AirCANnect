#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string>
#include <vector>

#include <ArduinoJson.h>

#include "resmed_device_model.h"
#include "rpc_payload.h"

namespace aircannect {

enum class As11SettingKind {
    Number,
    Enum,
    Bool,
    Text,
};

enum class As11SettingSource {
    Flat,
    TherapyProfile,
    FeatureProfile,
};

enum class As11ProfileId : uint8_t {
    Cpap = 0,
    AutoSet = 1,
    HerAuto = 2,
    Spont = 3,
    ST = 4,
    Timed = 5,
    VAuto = 6,
    ASV = 7,
    ASVAuto = 8,
    iVAPS = 9,
    PAC = 10,
    None = 255,
};

class As11StoredValue {
public:
    As11StoredValue() = default;
    As11StoredValue(const As11StoredValue &other);
    As11StoredValue(As11StoredValue &&other) noexcept;
    ~As11StoredValue();

    As11StoredValue &operator=(const As11StoredValue &other);
    As11StoredValue &operator=(As11StoredValue &&other) noexcept;

    bool set(const std::string &value);
    void clear();
    bool empty() const { return length_ == 0; }
    const char *c_str() const { return heap_ ? heap_ : inline_; }
    std::string str() const { return std::string(c_str(), length_); }

private:
    static constexpr size_t InlineCapacity = 23;

    char inline_[InlineCapacity + 1] = {};
    char *heap_ = nullptr;
    size_t length_ = 0;
};

struct As11SettingDef {
    const char *key;
    As11SettingSource source;
    As11ProfileId profile;
    // FeatureProfiles object path. TherapyProfiles use profile instead.
    const char *source_object;
    const char *source_field;
    const char *label;
    const char *group;
    const char *category;
    As11SettingKind kind;
    float min_value;
    float max_value;
    float step;
    const char *const *options;
    uint8_t option_count;
    uint16_t mode_mask;
    uint16_t scale_div;
    uint8_t decimals;
    // Optional protocol literals when display labels differ from AS11 values.
    const char *const *wire_options = nullptr;
    // Optional device codes, indexed by option; UI values remain option indices.
    const int16_t *wire_enum_values = nullptr;
    bool writable = true;
};

class As11SettingsCatalog {
public:
    As11SettingsCatalog() = default;
    As11SettingsCatalog(const As11SettingsCatalog &) = delete;
    As11SettingsCatalog &operator=(const As11SettingsCatalog &) = delete;
    ~As11SettingsCatalog();

    size_t count() const;
    const As11SettingDef &setting(size_t index) const;
    const As11SettingDef *find(const char *key) const;
    bool overlaid(const char *key) const;
    bool supports(const As11SettingDef &def) const;
    ResmedDeviceModel device_model() const { return device_model_; }
    bool set_device_model(ResmedDeviceModel model);
    uint32_t revision() const { return revision_; }

private:
    friend class As11SettingsState;

    struct RuntimeItem;

    bool apply_airbreak_info(JsonObjectConst info, bool &changed);
    bool equivalent(const As11SettingsCatalog &other) const;
    void clear_overlay();
    void swap(As11SettingsCatalog &other);

    void *allocation_ = nullptr;
    RuntimeItem *items_ = nullptr;
    size_t item_count_ = 0;
    uint32_t revision_ = 1;
    ResmedDeviceModel device_model_ = ResmedDeviceModel::AirSense11;
};

enum class As11SettingsInputKind : uint8_t {
    Unsupported,
    Number,
    Bool,
    Text,
};

struct As11SettingsInputField {
    std::string key;
    std::string text;
    double number = 0;
    As11SettingsInputKind kind = As11SettingsInputKind::Unsupported;
};

class As11SettingsWriteRequest {
public:
    bool parse(JsonObjectConst object);
    const As11SettingsInputField *find(const char *key) const;

private:
    std::vector<As11SettingsInputField> fields_;
};

struct As11PreparedSettingWrite {
    size_t catalog_index = 0;
    std::string pending_value;
};

struct As11PreparedSettingsWrite {
    std::string params_json = "{}";
    std::vector<As11PreparedSettingWrite> settings;
    size_t mapped_count = 0;

    bool empty() const { return settings.empty(); }
};

struct As11SettingCompositeOption {
    const char *label;
    int16_t enum_value;
    const char *numeric_raw;
};

struct As11SettingCompositeDef {
    const char *key;
    const char *label;
    const char *enum_key;
    const char *numeric_key;
    int16_t numeric_branch_enum_value;
    const char *group;
    const char *category;
    const As11SettingCompositeOption *options;
    uint8_t option_count;
};

bool as11_setting_option_index_for_rpc_name(const char *rpc_name,
                                            const char *wire_value,
                                            int16_t &index);
JsonVariantConst as11_setting_value_from_profiles(
    const As11SettingDef &def, JsonObjectConst profiles);
int as11_setting_device_option_index(const As11SettingDef &def,
                                    JsonVariantConst value);

class As11SettingsState {
public:
    static constexpr size_t MaxModes = 11;
    static constexpr size_t MaxProfileValues = 128;

    As11SettingsState() = default;
    As11SettingsState(const As11SettingsState &) = delete;
    As11SettingsState &operator=(const As11SettingsState &) = delete;
    ~As11SettingsState();

    bool apply_settings_get_response(RpcPayloadView payload,
                                     uint32_t now_ms,
                                     bool *complete_snapshot = nullptr);
    bool note_set_request(const As11PreparedSettingsWrite &write,
                          uint32_t now_ms);
    void note_set_response(bool is_error, uint32_t now_ms);
    void note_set_cancelled(const char *reason, uint32_t now_ms);
    bool expire_pending(uint32_t now_ms, uint32_t timeout_ms);

    void clear();
    void set_device_model(ResmedDeviceModel model);

    bool valid() const { return valid_; }
    bool airbreak_present() const { return airbreak_present_; }
    bool fgbl_service_reported() const { return fgbl_service_reported_; }
    uint32_t updated_ms() const { return updated_ms_; }

    std::string value(size_t index, int mode = -1) const;
    bool pending(size_t index) const {
        return pending_ && index < setting_capacity_ && pending_[index];
    }
    std::string pending_value(size_t index) const;
    uint32_t pending_since_ms(size_t index) const {
        if (!pending_since_ms_ || index >= setting_capacity_) return 0;
        return pending_since_ms_[index];
    }
    size_t pending_count() const { return pending_count_; }
    const std::string &last_write_status() const {
        return last_write_status_;
    }
    uint32_t last_write_ms() const { return last_write_ms_; }

    int mode_index() const;
    int mode_index_from_device_value(const std::string &value) const;
    uint16_t supported_mode_mask() const { return supported_mode_mask_; }
    bool setting_visible(size_t index, int mode) const;
    const As11SettingsCatalog &catalog() const { return catalog_; }
    ResmedDeviceModel device_model() const { return catalog_.device_model(); }

private:
    struct ProfileValueSlot {
        bool used = false;
        uint8_t mode = 0;
        uint8_t index = 0;
        As11StoredValue value;
    };

    bool ensure_storage();
    void release_storage();

    void clear_pending(size_t index);
    void clear_all_pending();
    void clear_profile_values();
    const As11StoredValue *profile_value(size_t index, int mode) const;
    bool set_profile_value(int mode,
                           size_t index,
                           const std::string &value);

    As11StoredValue *values_ = nullptr;
    As11StoredValue *pending_values_ = nullptr;
    ProfileValueSlot *profile_values_ = nullptr;

    bool *feature_present_ = nullptr;
    bool *pending_ = nullptr;
    uint32_t *pending_since_ms_ = nullptr;

    size_t setting_capacity_ = 0;
    size_t profile_capacity_ = 0;
    size_t pending_count_ = 0;

    As11SettingsCatalog catalog_;

    std::string last_write_status_;
    uint32_t last_write_ms_ = 0;
    uint32_t updated_ms_ = 0;
    uint16_t supported_mode_mask_ = 0;
    bool valid_ = false;
    bool airbreak_present_ = false;
    bool fgbl_service_reported_ = false;
};

size_t as11_setting_count();
const As11SettingDef &as11_setting(size_t index);
const As11SettingDef *as11_find_setting(const char *key);
std::string as11_setting_rpc_long_name(const As11SettingDef &def);
std::string as11_setting_rpc_long_name(const As11SettingDef &def,
                                       ResmedDeviceModel model);

size_t as11_setting_composite_count();
const As11SettingCompositeDef &as11_setting_composite(size_t index);

As11PreparedSettingsWrite as11_prepare_settings_write(
    const As11SettingsWriteRequest &request,
    int current_mode,
    const As11SettingsCatalog &catalog,
    JsonObjectConst raw_params = {});

bool as11_setting_visible_for_mode(const As11SettingDef &def, int mode);
bool as11_setting_readable_via_rpc(const As11SettingDef &def);
int as11_mode_index_from_value(const std::string &value);

std::string as11_settings_get_params_json();
std::string as11_settings_get_params_json(const As11SettingsCatalog &catalog);

}  // namespace aircannect
