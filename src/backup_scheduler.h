#pragma once

#include <string>

// Starts the wall-clock scheduled encrypted backup timer (idempotent, no-op in Guest mode).
void backup_scheduler_start();

// Re-evaluates schedule timers after settings changes without creating duplicate timers.
void backup_scheduler_reschedule();

// Cancels active timers and joins any running backup worker before application shutdown.
void backup_scheduler_shutdown();

// Triggers an immediate encrypted backup using the stored desktop keyring passphrase.
bool backup_scheduler_run_now(std::string &error);

bool backup_scheduler_is_running();
