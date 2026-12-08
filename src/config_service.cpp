#include "config_service.h"

#include "app_config_internal.h"
#include "debug_log.h"

#include <new>
#include <utility>

namespace aircannect {

ConfigService::~ConfigService() {
    clear_transaction();
}

bool ConfigService::begin() {
    const bool loaded = store_.begin();
    store_.apply_log_config();

    revision_ = 1;
    clear_transaction();
    return loaded;
}

void ConfigService::set_runtime_effects(ApplyRuntimeEffects apply,
                                        void *context) {
    apply_runtime_effects_ = apply;
    runtime_effects_context_ = context;
}

void ConfigService::activate_runtime_effects(bool apply_current) {
    runtime_effects_active_ = true;
    if (apply_current) publish_changes(AC_CONFIG_DIRTY_ALL);
}

bool ConfigService::begin_transaction() {
    if (transaction_active_) return false;

    transaction_store_ = new (std::nothrow) AppConfig(store_);
    if (!transaction_store_) return false;

    transaction_store_->begin_update();
    transaction_active_ = true;
    transaction_accepted_ = 0;
    transaction_changed_ = 0;
    transaction_dirty_ = 0;
    return true;
}

ConfigFieldUpdate ConfigService::set_transaction_value(
    const char *key,
    const String &value,
    bool preserve_secret_sentinel,
    bool provisionable_only) {
    ConfigFieldUpdate update;
    if (!transaction_active_) return update;

    const AppConfigFieldDescriptor *field = app_config_find_field(key);
    if (!field) {
        update.disposition = ConfigFieldDisposition::UnknownKey;
        return update;
    }
    if (provisionable_only &&
        (field->flags & AC_CONFIG_FIELD_PROVISIONABLE) == 0) {
        update.disposition = ConfigFieldDisposition::NotProvisionable;
        return update;
    }

    AppConfigStoreFieldResult field_result;
    if (!AppConfigFieldWriter::set_in_update(
            *transaction_store_, *field, value, preserve_secret_sentinel,
            field_result) ||
        !field_result.accepted) {
        update.disposition = ConfigFieldDisposition::InvalidValue;
        if (field->group == AppConfigGroup::Vpn) {
            transaction_error_ = "invalid_wireguard_value";
        }
        return update;
    }

    update.disposition = ConfigFieldDisposition::Accepted;
    update.changed = field_result.changed;
    update.dirty = field_result.dirty;

    transaction_accepted_++;
    if (field_result.changed) {
        transaction_changed_++;
        transaction_dirty_ |= field_result.dirty;
    }
    return update;
}

ConfigFieldUpdate ConfigService::set_transaction_keybindings(
    const ButtonBindingConfig &keybindings) {
    ConfigFieldUpdate update;
    if (!transaction_active_) return update;

    const ButtonBindingConfig before =
        transaction_store_->data().keybindings;
    if (!transaction_store_->set_keybindings(keybindings)) {
        update.disposition = ConfigFieldDisposition::InvalidValue;
        return update;
    }

    update.disposition = ConfigFieldDisposition::Accepted;
    update.changed = before != transaction_store_->data().keybindings;
    update.dirty = update.changed ? AC_CONFIG_DIRTY_KEYBINDINGS : 0;

    transaction_accepted_++;
    if (update.changed) {
        transaction_changed_++;
        transaction_dirty_ |= update.dirty;
    }
    return update;
}

ConfigTransactionResult ConfigService::commit_transaction() {
    return commit_prepared(prepare_transaction());
}

ConfigService::PreparedUpdate ConfigService::prepare_transaction() {
    PreparedUpdate prepared;
    auto &result = prepared.result_;
    if (!transaction_active_) return prepared;

    result.accepted_fields = transaction_accepted_;
    result.changed_fields = transaction_changed_;
    result.dirty = transaction_dirty_;
    result.revision = revision_;
    result.error = transaction_error_;
    if (!result.error && (transaction_dirty_ & AC_CONFIG_DIRTY_VPN)) {
        result.error = wireguard_config_reject_reason(
            transaction_store_->data().wireguard);
    }

    if (!result.error && (result.dirty & AC_CONFIG_DIRTY_SYSLOG)) {
        const auto &candidate = transaction_store_->data();
        if (candidate.syslog_enabled && candidate.syslog_host.isEmpty())
            result.error = "syslog_host_required";
    }

    if (result.error) {
        Log::logf(CAT_CONFIG, LOG_WARN,
                  "config transaction rejected reason=%s\n", result.error);
        clear_transaction();
        return prepared;
    }

    prepared.store_.reset(transaction_store_);
    transaction_store_ = nullptr;
    clear_transaction();
    return prepared;
}

ConfigTransactionResult ConfigService::commit_prepared(PreparedUpdate prepared) {
    ConfigTransactionResult result = prepared.result_;
    if (!prepared.valid()) return result;
    if (transaction_active_ || result.revision != revision_) {
        result.error = transaction_active_ ? "transaction_busy" : "config_changed";
        return result;
    }

    result.persisted = prepared.store_->commit_update(store_.data());
    if (!result.persisted) {
        result.error = "persist_failed";
        Log::logf(CAT_CONFIG, LOG_WARN, "config transaction persist failed\n");
    }

    if (result.persisted && result.dirty != 0) {
        store_ = std::move(*prepared.store_);
        revision_++;
        if (revision_ == 0) revision_ = 1;
        publish_changes(result.dirty);
    } else if (!result.persisted && result.dirty != 0 &&
               !store_.save_changed_fields(prepared.store_->data())) {
        Log::logf(CAT_CONFIG, LOG_ERROR,
                  "failed to restore config after transaction error\n");
    }
    result.revision = revision_;

    return result;
}

ConfigFieldUpdate ConfigService::set_value(
    const char *key,
    const String &value,
    bool preserve_secret_sentinel,
    ConfigTransactionResult *transaction) {
    ConfigFieldUpdate update;
    if (!begin_transaction()) return update;

    update = set_transaction_value(key, value, preserve_secret_sentinel);
    const ConfigTransactionResult committed = commit_transaction();
    if (transaction) *transaction = committed;
    return update;
}

ConfigFieldUpdate ConfigService::set_keybindings(
    const ButtonBindingConfig &keybindings,
    ConfigTransactionResult *transaction) {
    ConfigFieldUpdate update;
    if (!begin_transaction()) return update;

    update = set_transaction_keybindings(keybindings);
    const ConfigTransactionResult committed = commit_transaction();
    if (transaction) *transaction = committed;
    return update;
}

bool ConfigService::replace_as11_ble_credentials(
    const char *address,
    const char *client_id,
    const char *master_key_hex) {
    if (!address || !client_id || !master_key_hex || !begin_transaction()) {
        return false;
    }

    const String before_address =
        transaction_store_->data().as11_ble_address;
    const String before_client_id =
        transaction_store_->data().as11_ble_client_id;
    const String before_master_key =
        transaction_store_->data().as11_ble_master_key;
    if (!transaction_store_->set_as11_ble_credentials(
            address, client_id, master_key_hex)) {
        clear_transaction();
        return false;
    }

    const AppConfigData &after = transaction_store_->data();
    const bool changed = before_address != after.as11_ble_address ||
                         before_client_id != after.as11_ble_client_id ||
                         before_master_key != after.as11_ble_master_key;
    transaction_accepted_ = 1;
    transaction_changed_ = changed ? 1 : 0;
    transaction_dirty_ = changed ? AC_CONFIG_DIRTY_AS11_TRANSPORT : 0;
    return commit_transaction().persisted;
}

bool ConfigService::complete_onboarding(const char *http_user,
                                        const char *http_password) {
    if (store_.data().onboarding_complete && !http_user && !http_password) {
        return true;
    }
    if (!begin_transaction()) return false;

    if (http_user) {
        const ConfigFieldUpdate user_update = set_transaction_value(
            "http_user", http_user, false);
        if (!user_update.accepted()) {
            clear_transaction();
            return false;
        }
    }

    if (http_password) {
        const ConfigFieldUpdate password_update = set_transaction_value(
            "http_pass", http_password, true);
        if (!password_update.accepted()) {
            clear_transaction();
            return false;
        }
    }

    const ConfigFieldUpdate update = set_transaction_value(
        AC_CONFIG_ONBOARDING_KEY, "1", false);
    if (!update.accepted()) {
        clear_transaction();
        return false;
    }

    return commit_transaction().persisted;
}

ConfigTransactionResult ConfigService::reset() {
    ConfigTransactionResult result;
    if (transaction_active_) return result;

    AppConfig *candidate = new (std::nothrow) AppConfig(store_);
    if (!candidate) return result;

    result.accepted_fields = 1;
    result.dirty = AC_CONFIG_DIRTY_ALL;
    result.persisted = candidate->factory_reset();

    if (result.persisted) {
        store_ = std::move(*candidate);
        result.changed_fields = 1;

        revision_++;
        if (revision_ == 0) revision_ = 1;
        publish_changes(result.dirty);
    } else if (!store_.save()) {
        Log::logf(CAT_CONFIG, LOG_ERROR,
                  "failed to restore config after reset error\n");
    }
    delete candidate;

    result.revision = revision_;
    return result;
}

void ConfigService::clear_transaction() {
    delete transaction_store_;
    transaction_store_ = nullptr;
    transaction_active_ = false;
    transaction_accepted_ = 0;
    transaction_changed_ = 0;
    transaction_dirty_ = 0;
    transaction_error_ = nullptr;
}

void ConfigService::publish_changes(uint32_t dirty) {
    if (dirty & (AC_CONFIG_DIRTY_HOSTNAME |
                 AC_CONFIG_DIRTY_LOG_LEVELS |
                 AC_CONFIG_DIRTY_SYSLOG |
                 AC_CONFIG_DIRTY_FILE_LOG)) {
        store_.apply_log_config();
    }

    if (!runtime_effects_active_ || !apply_runtime_effects_) return;
    apply_runtime_effects_(runtime_effects_context_, store_.data(), dirty);
}

}  // namespace aircannect
