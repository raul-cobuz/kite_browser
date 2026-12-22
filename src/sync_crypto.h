#pragma once

#include <string>

bool encrypted_payload(const std::string &bytes);
bool encrypt_sync(std::string &bytes, const char *password, std::string &error);
bool decrypt_sync(std::string &bytes, const char *password, std::string &error);
