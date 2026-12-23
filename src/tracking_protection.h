#pragma once

// Installs the link-cleaning and privacy-signal user scripts according to the
// current tracking-protection settings (Standard / Strict).
void tracking_protection_init();

// Adds or removes the user script. Already-loaded pages keep the previous
// behavior until they are reloaded.
void tracking_protection_set_enabled(bool enabled);

// Re-syncs the injected scripts after switching between Standard and Strict mode.
void tracking_protection_reload();
