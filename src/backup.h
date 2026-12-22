#pragma once

#include <string>

bool backup_profile(const char *path, std::string &error);
bool restore_profile(const char *path, std::string &name, std::string &error);
