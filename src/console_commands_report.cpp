#include "console_commands.h"
#include "console_commands_report.h"

#include <string.h>

#include "board_report.h"
#include "management_console_utils.h"
#include "report_task.h"
#include "utc_time.h"

namespace aircannect {
namespace {

const char *report_condition_name(ReportTaskCondition condition) {
    switch (condition) {
        case ReportTaskCondition::Working: return "working";
        case ReportTaskCondition::Waiting: return "waiting";
        case ReportTaskCondition::Complete: return "complete";
        case ReportTaskCondition::Failed: return "failed";
        case ReportTaskCondition::Stopped:
        default: return "stopped";
    }
}

const char *report_operation_name(const ReportTaskOperationalSnapshot &status) {
    switch (status.operation) {
        case ReportTaskOperation::LoadingCatalog: return "loading_catalog";
        case ReportTaskOperation::LoadingStoreCatalog:
            return "loading_report_index";
        case ReportTaskOperation::RefreshingCatalog:
            return "refreshing_catalog";
        case ReportTaskOperation::CheckingSpools: return "checking_spools";
        case ReportTaskOperation::Building: return "building";
        case ReportTaskOperation::Publishing: return "publishing";
        case ReportTaskOperation::SavingCatalog: return "saving_catalog";
        case ReportTaskOperation::RepairingDates: return "repairing_dates";
        case ReportTaskOperation::None:
            return status.wait_reason == ReportTaskWaitReason::Catalog
                ? "waiting_for_catalog" : "--";
        default: return "--";
    }
}

void print_report_sleep_day(Print &out, SleepDayId sleep_day) {
    char day[9] = {};
    if (!sleep_day.format_yyyymmdd(day, sizeof(day))) return;

    out.print(" night=");
    out.print(day);
}

void print_report_status(Print &out, const ReportTask &task) {
    ReportTaskOperationalSnapshot status;
    if (!task.operational_snapshot(status)) {
        out.println("[REPORT] status temporarily unavailable");
        return;
    }

    out.print("[REPORT] state=");
    out.print(report_condition_name(status.condition));
    if (status.condition == ReportTaskCondition::Waiting) {
        out.print(" reason=");
        out.print(report_wait_reason_name(status.wait_reason));
    }

    if (status.condition == ReportTaskCondition::Working ||
        status.condition == ReportTaskCondition::Waiting) {
        out.print(" operation=");
        out.print(report_operation_name(status));
    }

    print_report_sleep_day(out, status.sleep_day);
    if (status.retry_in_ms) {
        out.print(" retry_in_ms=");
        out.print(static_cast<unsigned long>(status.retry_in_ms));
    }
    if (status.condition == ReportTaskCondition::Complete) {
        out.print(" nights=");
        out.print(static_cast<unsigned long>(status.catalog_nights));
    }
    if (status.preserved_source_nights) {
        out.print(" preserved_source_nights=");
        out.print(static_cast<unsigned long>(status.preserved_source_nights));
    }
    if (status.error[0]) {
        out.print(" error=");
        out.print(status.error);
    }
    if (status.warning[0]) {
        out.print(" warning=");
        out.print(status.warning);
    }
    out.println();
}

void print_report_stats(Print &out, const ReportTask &task) {
    ReportTaskDiagnosticSnapshot status;
    if (!task.diagnostic_snapshot(status)) {
        out.println("[REPORT] stats temporarily unavailable");
        return;
    }

    out.print("[REPORT queue] task=");
    out.print(static_cast<unsigned long>(status.commands_queued));
    out.print(" engine=");
    out.print(static_cast<unsigned long>(status.engine_queued));
    out.print(" dropped=");
    out.print(static_cast<unsigned long>(status.command_drops));
    out.print(" failed=");
    out.println(static_cast<unsigned long>(status.command_failures));

    if (status.last_failure.operation[0]) {
        char day[9] = "--";
        if (status.last_failure.sleep_day.valid()) {
            status.last_failure.sleep_day.format_yyyymmdd(day, sizeof(day));
        }
        out.print("[REPORT failure] op=");
        out.print(status.last_failure.operation);
        out.print(" night=");
        out.print(day);
        out.print(" error=");
        out.print(status.last_failure.error);
        out.print(" at_ms=");
        out.print(static_cast<unsigned long>(status.last_failure.occurred_ms));
        out.print(" retry_ms=");
        out.println(static_cast<unsigned long>(status.last_failure.retry_ms));
    }

    out.print("[REPORT catalog] nights=");
    out.print(static_cast<unsigned long>(status.catalog_nights));
    out.print(" materialized=");
    out.print(static_cast<unsigned long>(status.materialized_nights));
    out.print(" files=");
    out.print(static_cast<unsigned long>(status.catalog_files_indexed));
    out.print('/');
    out.print(static_cast<unsigned long>(status.catalog_files_seen));
    out.print(" sessions=");
    out.print(static_cast<unsigned long>(status.catalog_sessions));
    if (status.history_counts_known) {
        out.printf(" time_conflicts=%lu unresolved_history=%lu",
                   static_cast<unsigned long>(status.time_conflict_nights),
                   static_cast<unsigned long>(status.unresolved_history_nights));
    } else {
        out.print(" time_conflicts=-- unresolved_history=--");
    }
    out.print(" summary_rejected=");
    out.print(static_cast<unsigned long>(status.summary_rejected_records));
    out.print(" generation=");
    out.print(static_cast<unsigned long>(status.catalog_generation));
    out.print('/');
    out.println(static_cast<unsigned long>(
        status.durable_catalog_generation));

    const auto &archive = status.summary_archive;
    char from[32] = "--";
    if (archive.from_ms) format_utc_iso8601_ms(archive.from_ms, from, sizeof(from));

    out.printf("[Summary archive] active=%s reason=%s from=%s segment=%lu sequence=%llu records=%u "
               "new=%u changed=%u damaged=%lu dropped=%lu permanent=%lu last_rejection=%s "
               "blocked=%u last_block=%s retries=%lu recovery=%s error=%s\n",
               archive.active ? "yes" : "no",
               summary_fetch_reason_name(archive.reason), from,
               static_cast<unsigned long>(archive.segment),
               static_cast<unsigned long long>(archive.sequence),
               static_cast<unsigned>(archive.records),
               static_cast<unsigned>(archive.new_records),
               static_cast<unsigned>(archive.changed),
               static_cast<unsigned long>(archive.damaged_records),
               static_cast<unsigned long>(status.summary_archive_drops),
               static_cast<unsigned long>(status.summary_permanent_drops),
               status.summary_last_rejection[0] ? status.summary_last_rejection : "--",
               static_cast<unsigned>(archive.blocked_archives),
               archive.last_block_reason ? archive.last_block_reason : "--",
               static_cast<unsigned long>(status.summary_archive_retries),
               archive.recovery_reason[0] ? archive.recovery_reason : "--",
               archive.error[0] ? archive.error : "--");
}

bool parse_report_sleep_day(String value, SleepDayId &sleep_day) {
    value.trim();
    return value.length() == 8 &&
           SleepDayId::from_yyyymmdd(value.c_str(), sleep_day);
}

void print_report_night(Print &out,
                        const NightCatalog &catalog,
                        const NightCatalogRecord &night) {
    char day[9] = {};
    night.sleep_day.format_yyyymmdd(day, sizeof(day));
    out.print("  ");
    out.print(day);
    out.print(" duration_min=");
    out.print(static_cast<unsigned long>(
        night_catalog_duration_minutes(catalog, night)));
    out.print(" sessions=");
    out.print(static_cast<unsigned long>(night.session_count));
    out.print(" sources=0x");
    out.println(static_cast<unsigned>(night.source_flags), HEX);
}

}  // namespace

ReportConsoleCommands::ReportConsoleCommands(ReportTask &report)
    : report_(report) {}

void ReportConsoleCommands::print_memory_detail(Print &out) {
    const auto usage = report_.memory_usage();
    out.printf("[MEM owner] reports nights=%u catalog=%u metadata_records=%u "
               "metadata_cache=%u summary=%u\n",
               static_cast<unsigned>(usage.nights),
               static_cast<unsigned>(usage.night_catalog_bytes),
               static_cast<unsigned>(usage.metadata_records_bytes),
               static_cast<unsigned>(usage.metadata_cache_bytes),
               static_cast<unsigned>(usage.summary_bytes));
}

bool ReportConsoleCommands::execute(const String &command,
                                    const String &rest_arg,
                                    Print &out,
                                    ConsoleCommandSession &session) {
    if (command != "report") return false;

    String rest = rest_arg;
    rest.trim();
    rest.toLowerCase();
    if (rest == "repair_dates" || rest == "repair_dates preview" ||
        rest == "repair_dates apply") {
        if (rest != "repair_dates") {
            if (repair_wait_generation_) {
                out.println("[REPORT dates] command still running");
                return true;
            }

            ++request_generation_;
            if (!request_generation_) ++request_generation_;

            const auto admission = report_.request_date_repair(
                rest == "repair_dates apply", request_generation_);

            if (admission == OperationAdmission::Accepted) {
                repair_session_id_ = session.id;
                repair_wait_generation_ = request_generation_;
                repair_last_output_ms_ = millis();
            }
            out.println(admission == OperationAdmission::Accepted
                ? "[REPORT dates] requested" : "[REPORT dates] request rejected or busy");
            return true;
        }
        ReportTaskDiagnosticSnapshot diagnostic;
        if (!report_.diagnostic_snapshot(diagnostic) ||
            !print_date_repair(out, diagnostic)) {
            out.println("[REPORT dates] status temporarily unavailable");
        }
        return true;
    }
    if (!rest.length() || rest == "status") {
        print_report_status(out, report_);
        return true;
    }
    if (rest == "list" || rest.startsWith("list ")) {
        String selector = rest.substring(4);
        selector.trim();
        const bool single = selector.length() != 0;
        SleepDayId day;
        if (single && selector != "latest" && !parse_report_sleep_day(selector, day)) {
            out.println("[REPORT] usage: report list [latest|YYYYMMDD]");
            return true;
        }

        const auto days = report_.indexed_days_snapshot(true);
        if (!days) {
            out.println("[REPORT] night catalog unavailable");
            return true;
        }
        if (list_.session) {
            out.println("[REPORT] list still running");
            return true;
        }

        if (!day.valid()) day = days->nearest(INT32_MAX, false);
        if (single && (!day.valid() || !days->contains(day))) {
            out.println("[REPORT] night not found");
            return true;
        }

        out.println("[REPORT list]");
        if (!day.valid()) out.println("  no therapy nights indexed");
        else list_ = {days, day, session.id, single};
        return true;
    }
    if (rest == "rebuild") {
        out.println("[REPORT] usage: report rebuild latest|YYYYMMDD [YYYYMMDD]");
        return true;
    }
    if (!rest.startsWith("rebuild ")) {
        print_unknown_command(
            out, "REPORT",
            "report, report status, report list [latest|YYYYMMDD], "
            "report rebuild latest|YYYYMMDD [YYYYMMDD], report repair_dates [preview|apply]");
        return true;
    }

    const String args = rest.substring(strlen("rebuild "));
    int position = 0;
    String selector;
    String end;
    String extra;
    const bool has_selector = parse_console_arg(args, position, selector);
    const bool has_end = parse_console_arg(args, position, end);
    if (!has_selector || parse_console_arg(args, position, extra) ||
        (selector == "latest" && has_end)) {
        out.println("[REPORT] usage: report rebuild latest|YYYYMMDD [YYYYMMDD]");
        return true;
    }

    const auto days = report_.indexed_days_snapshot(true);
    if (!days) {
        out.println("[REPORT] night catalog unavailable");
        return true;
    }

    SleepDayId first_day;
    SleepDayId last_day;
    if (selector == "latest") {
        first_day = days->nearest(INT32_MAX, false);
    } else if (selector != "latest" &&
               !parse_report_sleep_day(selector, first_day)) {
        out.println("[REPORT] usage: report rebuild latest|YYYYMMDD [YYYYMMDD]");
        return true;
    }
    last_day = first_day;
    if (has_end && (!parse_report_sleep_day(end, last_day) ||
                    last_day < first_day)) {
        out.println("[REPORT] usage: report rebuild latest|YYYYMMDD [YYYYMMDD]");
        return true;
    }
    if (!has_end && (!first_day.valid() || !days->contains(first_day))) {
        out.println("[REPORT] night not found");
        return true;
    }

    ++request_generation_;
    if (!request_generation_) ++request_generation_;

    const OperationAdmission admitted = report_.request_rebuild(
        first_day, last_day, request_generation_);
    if (admitted == OperationAdmission::Accepted) {
        request_session_id_ = session.id;
        request_wait_generation_ = request_generation_;
        request_completed_ = 0;

        out.print("[REPORT] rebuild requested");
        print_report_sleep_day(out, first_day);
        if (last_day != first_day) {
            char end_day[9] = {};
            last_day.format_yyyymmdd(end_day, sizeof(end_day));
            out.print("..");
            out.print(end_day);
        }
        out.println();
    } else if (admitted == OperationAdmission::Busy) {
        out.println("[REPORT] rebuild or request queue busy");
    } else {
        out.println("[REPORT] request rejected");
    }
    return true;
}

bool ReportConsoleCommands::print_date_repair(
    Print &out, const ReportTaskDiagnosticSnapshot &diagnostic) {
    if (diagnostic.date_repair_request_rejected) {
        out.println("[REPORT dates] failed error=date_repair_not_ready; run preview again");
        return true;
    }

    const auto &status = diagnostic.date_repair;
    const auto preview = status.state == ReportDateRepairState::Preview
        ? report_.date_repair_preview() : nullptr;
    if (status.state == ReportDateRepairState::Preview && status.candidates && !preview) return false;

    out.printf("[REPORT dates] state=%s wait=%s scanned=%lu inspected=%lu "
               "candidates=%lu restored=%lu archived=%lu files=%lu error=%s\n",
        report_date_repair_state_name(status.state), report_wait_reason_name(diagnostic.date_repair_wait_reason),
        static_cast<unsigned long>(status.scanned_files), static_cast<unsigned long>(status.inspected_files),
        static_cast<unsigned long>(status.candidates),
        static_cast<unsigned long>(status.restored), static_cast<unsigned long>(status.archived),
        static_cast<unsigned long>(status.completed_files), status.error[0] ? status.error : "--");

    if (status.state == ReportDateRepairState::Preview) {
        if (preview) out.write(preview->data(), preview->size());
        if (!status.candidates) out.println("[REPORT dates] no dates to repair");
    }
    return true;
}

void ReportConsoleCommands::poll_pending(
    Print &out,
    ConsoleCommandSession &session) {
    if (list_.session && session.id == list_.session) {
        const auto error = list_.poll(report_, [&](const NightCatalog &owner, const NightCatalogRecord &night) {
            print_report_night(out, owner, night);
        });
        if (error) out.printf("[REPORT] %s\n", error);
    }

    if (repair_session_id_ && session.id == repair_session_id_) {
        ReportTaskDiagnosticSnapshot diagnostic;
        if (report_.diagnostic_snapshot(diagnostic) &&
            diagnostic.date_repair_request_generation == repair_wait_generation_) {
            const auto state = diagnostic.date_repair.state;
            const bool complete = diagnostic.date_repair_request_rejected ||
                state == ReportDateRepairState::Preview ||
                state == ReportDateRepairState::Complete ||
                state == ReportDateRepairState::Failed;
            const uint32_t now = millis();

            if (complete || now - repair_last_output_ms_ >= 5000) {
                if (print_date_repair(out, diagnostic)) {
                    repair_last_output_ms_ = now;
                    if (complete) {
                        repair_session_id_ = 0;
                        repair_wait_generation_ = 0;
                    }
                }
            }
        }
    }

    if (!request_session_id_ || session.id != request_session_id_) return;

    const ReportRebuildStatus status = report_.rebuild_status();
    if (!status.generation) return;
    if (status.generation != request_wait_generation_) {
        out.println("[REPORT] rebuild result superseded");
        cancel_pending(session);
        return;
    }

    if (status.completed != request_completed_) {
        const ReportEngineCompletion &completion = status.last_completion;
        const bool success = completion.outcome.disposition ==
            OperationDisposition::Succeeded;
        const bool retained = completion.retained_for_missing_sources();
        out.print(retained ? "[REPORT] rebuild unavailable" :
                  success ? "[REPORT] rebuild complete" :
                            "[REPORT] rebuild failed");
        print_report_sleep_day(out, completion.request.artifact.sleep_day);
        if (retained) {
            out.print("; sources incomplete; saved report kept");
        } else if (!success) {
            out.print(" error=");
            out.print(completion.error[0] ? completion.error :
                                           "report_build_failed");
        }
        out.println();
        request_completed_ = status.completed;
    }

    if (status.active) return;
    if (status.first_day != status.last_day) {
        out.print("[REPORT] rebuild range finished completed=");
        out.print(static_cast<unsigned long>(status.completed));
        out.print(" retained=");
        out.print(static_cast<unsigned long>(status.retained));
        out.print(" failed=");
        out.println(static_cast<unsigned long>(status.failed));
    } else if (!status.completed) {
        out.println("[REPORT] night not found");
    }

    request_session_id_ = 0;
    request_wait_generation_ = 0;
    request_completed_ = 0;
}

bool ReportConsoleCommands::pending_output(
    const ConsoleCommandSession &session) const {
    return (list_.session && list_.session == session.id) ||
           (request_session_id_ && request_wait_generation_ &&
            session.id == request_session_id_) ||
           (repair_session_id_ && repair_wait_generation_ &&
            session.id == repair_session_id_);
}

void ReportConsoleCommands::cancel_pending(
    ConsoleCommandSession &session) {
    if (list_.session == session.id) list_ = {};

    if (session.id == repair_session_id_) {
        repair_session_id_ = 0;
        repair_wait_generation_ = 0;
    }
    if (session.id != request_session_id_) return;

    request_session_id_ = 0;
    request_wait_generation_ = 0;
    request_completed_ = 0;
}

void ReportConsoleCommands::stop(ConsoleCommandSession &session) {
    cancel_pending(session);
}

bool ReportConsoleCommands::print_scoped_stats(const String &scope,
                                               Print &out) {
    if (scope != "report") return false;

    print_report_stats(out, report_);
    return true;
}

}  // namespace aircannect
