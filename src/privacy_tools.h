#pragma once

#include "sync.h"

bool interactive_sync(SyncResult *result, std::string &error, int encryption_change = 0);
void profile_archive_dialog(bool restore);
