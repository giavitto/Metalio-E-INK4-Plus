#pragma once

/** @brief Toggle voice-note recording directly over the active Reader page (side AI/BOOT long press). */
void BookNotesUi_ToggleVoice();

/** @brief Open the monochrome Notes Drawer overlay over the active Reader screen. */
void BookNotesUi_OpenDrawer();

/** @brief Close the Notes Drawer if open (also stops any active recording/playback cleanly). */
void BookNotesUi_CloseDrawer();

/** @brief True if the Notes Drawer overlay is currently open. */
bool BookNotesUi_IsOpen();
