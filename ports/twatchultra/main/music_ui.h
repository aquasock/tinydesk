/*
 * music_ui.h - the Music window: a folder browser over music_player.
 *
 * Registered as an ordinary TinyDesk app, so it appears in the Start menu and
 * opens like any other window. It does not start or own playback; see
 * music_ui.c for why that separation matters.
 */
#ifndef TWATCH_MUSIC_UI_H
#define TWATCH_MUSIC_UI_H

void music_ui_register(void);

#endif
