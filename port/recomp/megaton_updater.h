// Self-update for the installed Megaton NSP: checks the latest GitHub release, downloads fo3.nsp to the SD card and
// installs it over the running title through NCM/NS (the same path the homebrew installers use).
#pragma once
#include "megaton_ui.h"

// Call once after the game folder is known (sdmc:/switch/megaton). Starts the background check for a new release.
void megaton_update_init(const char* game_dir);
// The "UPDATE NSP" menu action: check, download+install, or (once installed, after the menu's confirmation) close
// Megaton so the new build is used on the next launch. It never reboots the console.
void megaton_update_action();
// Thread-safe copy of the current state for the menu.
void megaton_update_get(MegatonUpdateInfo* out);
// The version this build reports to the release check.
const char* megaton_update_version();
