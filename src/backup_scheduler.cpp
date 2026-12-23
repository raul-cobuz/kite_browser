#include "backup_scheduler.h"

#include <glib.h>
#include <glib/gstdio.h>
#include <sodium.h>

#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "backup.h"
#include "backup_schedule.h"
#include "browser_window.h"
#include "history.h"
#include "profile.h"
#include "secrets.h"
#include "settings.h"

namespace fs = std::filesystem;

namespace {

constexpr guint kStartupDelaySeconds = 5;
constexpr guint kPeriodicCheckSeconds = 60;

struct BackupJob {
    std::string dest_path;
    std::string folder;
    std::string profile_id;
    int retention = KITE_BACKUP_DEFAULT_RETENTION;
    std::string snap_dir;
    std::string snap_db_path;
    std::string passphrase;

    bool ok = false;
    size_t pruned = 0;
    gint64 finished_at_us = 0;
    std::string error;
    std::string prune_error;

    ~BackupJob() {
        if (!passphrase.empty())
            sodium_memzero(passphrase.data(), passphrase.size());
        if (!snap_dir.empty()) {
            std::error_code ec;
            fs::remove_all(snap_dir, ec);
        }
    }
};

struct SchedulerState {
    std::mutex mu;
    bool started = false;
    std::atomic<bool> shutting_down{false};
    bool in_flight = false;
    guint startup_timer_id = 0;
    guint periodic_timer_id = 0;
    guint idle_id = 0;
    std::thread worker;
    std::unique_ptr<BackupJob> active_job;
};

SchedulerState g_sched;

void clear_string_secret(std::string &s) {
    if (!s.empty()) {
        sodium_memzero(s.data(), s.size());
        s.clear();
    }
}

void finalize_completed_job() {
    if (g_sched.worker.joinable())
        g_sched.worker.join();

    std::unique_ptr<BackupJob> job;
    {
        std::lock_guard<std::mutex> lock(g_sched.mu);
        job = std::move(g_sched.active_job);
        g_sched.in_flight = false;
        g_sched.idle_id = 0;
    }

    kite_unregister_active_secret(KITE_SCHEDULED_BACKUP_SECRET_KEY);
    if (!job)
        return;

    if (job->ok) {
        gint64 ts = job->finished_at_us > 0 ? job->finished_at_us : g_get_real_time();
        settings_set_backup_last_success_us(ts);
        std::string status = "Encrypted backup completed";
        if (job->pruned > 0) {
            status += " (pruned " + std::to_string(job->pruned) + " old backup" +
                      (job->pruned == 1 ? "" : "s") + ")";
        } else if (!job->prune_error.empty()) {
            status += " (retention cleanup warning: " + job->prune_error + ")";
        }
        settings_set_backup_last_status(status.c_str());
        save_settings();
        g_print("[Kite] Scheduled encrypted backup saved to %s\n", job->dest_path.c_str());
    } else {
        std::string err = job->error.empty() ? "Scheduled backup failed." : kite_redact_secrets(job->error);
        settings_set_backup_last_status(("Failed: " + err).c_str());
        save_settings();
        g_printerr("[Kite] Scheduled backup failed: %s\n", err.c_str());
    }
}

gboolean on_job_idle_complete(gpointer) {
    finalize_completed_job();
    return G_SOURCE_REMOVE;
}

void worker_entry(BackupJob *job) {
    if (!job)
        return;

    std::string err;
    job->ok = backup_profile_scheduled(job->dest_path.c_str(), job->passphrase.c_str(),
                                       job->snap_db_path.c_str(), err);
    clear_string_secret(job->passphrase);

    if (!job->snap_dir.empty()) {
        std::error_code ec;
        fs::remove_all(job->snap_dir, ec);
        job->snap_dir.clear();
        job->snap_db_path.clear();
    }

    if (job->ok)
        job->pruned = backup_prune_old_scheduled(job->folder, job->profile_id, job->retention, &job->prune_error);

    job->error = kite_redact_secrets(err);
    job->prune_error = kite_redact_secrets(job->prune_error);
    job->finished_at_us = g_get_real_time();

    std::lock_guard<std::mutex> lock(g_sched.mu);
    if (!g_sched.shutting_down.load() && g_sched.idle_id == 0)
        g_sched.idle_id = g_idle_add(on_job_idle_complete, nullptr);
}

bool launch_backup_job(bool manual_trigger, std::string &error_out) {
    error_out.clear();
    if (g_sched.shutting_down.load()) {
        error_out = "Browser is shutting down.";
        return false;
    }
    if (profile_is_guest()) {
        error_out = "Scheduled backups are unavailable in Guest profiles.";
        return false;
    }
    if (!history_is_ready()) {
        error_out = "Profile database is not ready.";
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(g_sched.mu);
        if (g_sched.in_flight) {
            error_out = "A backup is already running.";
            return false;
        }
    }

    const gint64 now_us = g_get_real_time();
    auto record_skip_or_failure = [&](const std::string &msg) {
        std::string safe = kite_redact_secrets(msg);
        error_out = safe;
        settings_set_backup_last_attempt_us(now_us);
        settings_set_backup_last_status(safe.c_str());
        save_settings();
        if (!manual_trigger)
            g_printerr("[Kite] %s\n", safe.c_str());
    };

    std::string folder;
    if (!backup_validate_destination_dir(settings_backup_folder(),
                                         profile_config_dir(),
                                         profile_data_dir(),
                                         profile_cache_dir(),
                                         true,
                                         folder,
                                         error_out)) {
        record_skip_or_failure("Skipped backup: " + error_out);
        return false;
    }

    std::string passphrase;
    bool keyring_unavail = false;
    std::string key_err;
    if (!backup_passphrase_lookup(passphrase, keyring_unavail, key_err)) {
        clear_string_secret(passphrase);
        std::string reason = keyring_unavail
            ? ("Skipped backup: desktop keyring unavailable (" + key_err + ").")
            : ("Skipped backup: " + key_err);
        record_skip_or_failure(reason);
        return false;
    }

    const char *pid = profile_current_id();
    std::string profile_id = (pid && *pid) ? pid : "default";
    std::string dest_path = backup_next_available_path(folder, profile_id, now_us, error_out);
    if (dest_path.empty()) {
        clear_string_secret(passphrase);
        record_skip_or_failure("Skipped backup: " + error_out);
        return false;
    }

    // Flush mutable app state on the main thread before taking the SQLite snapshot.
    settings_set_backup_last_attempt_us(now_us);
    settings_set_backup_last_status("Encrypted backup in progress…");
    save_settings();
    save_browser_session();

    g_autofree gchar *snap_dir = g_dir_make_tmp("kite-sched-snap-XXXXXX", nullptr);
    if (!snap_dir) {
        clear_string_secret(passphrase);
        record_skip_or_failure("Could not create temporary snapshot directory.");
        return false;
    }
    std::string snap_db = (fs::path(snap_dir) / "kite.db").string();
    if (!history_snapshot(snap_db.c_str())) {
        clear_string_secret(passphrase);
        std::error_code ec;
        fs::remove_all(snap_dir, ec);
        record_skip_or_failure("Could not snapshot profile database.");
        return false;
    }

    kite_register_active_secret(KITE_SCHEDULED_BACKUP_SECRET_KEY, passphrase);

    auto job = std::make_unique<BackupJob>();
    job->dest_path = std::move(dest_path);
    job->folder = std::move(folder);
    job->profile_id = std::move(profile_id);
    job->retention = settings_backup_retention();
    job->snap_dir = snap_dir;
    job->snap_db_path = std::move(snap_db);
    job->passphrase = std::move(passphrase);

    if (g_sched.worker.joinable())
        g_sched.worker.join();

    BackupJob *raw_job = job.get();
    {
        std::lock_guard<std::mutex> lock(g_sched.mu);
        g_sched.active_job = std::move(job);
        g_sched.in_flight = true;
    }

    g_sched.worker = std::thread(worker_entry, raw_job);
    return true;
}

void maybe_run_scheduled_backup() {
    if (g_sched.shutting_down.load() || profile_is_guest())
        return;

    BackupScheduleState st;
    st.enabled = settings_backup_enabled();
    st.interval_hours = settings_backup_interval_hours();
    st.last_success_us = settings_backup_last_success_us();
    st.last_attempt_us = settings_backup_last_attempt_us();

    const gint64 now_us = g_get_real_time();
    if (!backup_is_due(st, now_us))
        return;

    std::string ignored;
    launch_backup_job(false, ignored);
}

gboolean on_startup_timer(gpointer) {
    {
        std::lock_guard<std::mutex> lock(g_sched.mu);
        g_sched.startup_timer_id = 0;
    }
    maybe_run_scheduled_backup();
    return G_SOURCE_REMOVE;
}

gboolean on_periodic_timer(gpointer) {
    maybe_run_scheduled_backup();
    return G_SOURCE_CONTINUE;
}

void stop_timers() {
    guint s_id = 0;
    guint p_id = 0;
    {
        std::lock_guard<std::mutex> lock(g_sched.mu);
        s_id = g_sched.startup_timer_id;
        p_id = g_sched.periodic_timer_id;
        g_sched.startup_timer_id = 0;
        g_sched.periodic_timer_id = 0;
    }
    if (s_id != 0)
        g_source_remove(s_id);
    if (p_id != 0)
        g_source_remove(p_id);
}

} // namespace

void backup_scheduler_start() {
    if (profile_is_guest())
        return;

    std::lock_guard<std::mutex> lock(g_sched.mu);
    if (g_sched.started)
        return;
    g_sched.shutting_down.store(false);
    g_sched.started = true;
    if (settings_backup_enabled() && g_sched.startup_timer_id == 0)
        g_sched.startup_timer_id = g_timeout_add_seconds(kStartupDelaySeconds, on_startup_timer, nullptr);
    if (g_sched.periodic_timer_id == 0)
        g_sched.periodic_timer_id = g_timeout_add_seconds(kPeriodicCheckSeconds, on_periodic_timer, nullptr);
}

void backup_scheduler_reschedule() {
    if (profile_is_guest())
        return;

    stop_timers();
    {
        std::lock_guard<std::mutex> lock(g_sched.mu);
        g_sched.started = true;
        g_sched.shutting_down.store(false);
        if (g_sched.periodic_timer_id == 0)
            g_sched.periodic_timer_id = g_timeout_add_seconds(kPeriodicCheckSeconds, on_periodic_timer, nullptr);
    }
    maybe_run_scheduled_backup();
}

void backup_scheduler_shutdown() {
    g_sched.shutting_down.store(true);
    stop_timers();

    guint idle = 0;
    {
        std::lock_guard<std::mutex> lock(g_sched.mu);
        idle = g_sched.idle_id;
        g_sched.idle_id = 0;
        g_sched.started = false;
    }
    if (idle != 0)
        g_source_remove(idle);

    if (g_sched.worker.joinable())
        g_sched.worker.join();

    if (g_sched.active_job)
        finalize_completed_job();
}

bool backup_scheduler_run_now(std::string &error) {
    return launch_backup_job(true, error);
}

bool backup_scheduler_is_running() {
    std::lock_guard<std::mutex> lock(g_sched.mu);
    return g_sched.in_flight;
}
