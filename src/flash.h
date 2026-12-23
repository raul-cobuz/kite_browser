#pragma once

#include <webkit2/webkit2.h>

void flash_register_runtime(WebKitWebContext *context);
void flash_init_embeds();
void flash_clear_sites();
const char *flash_player_content();
