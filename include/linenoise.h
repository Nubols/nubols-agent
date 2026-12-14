/* linenoise.h -- VERSION 1.0
 *
 * Guerrilla line editing library against the idea that a line editing lib
 * needs to be 20,000 lines of C code.
 *
 * See linenoise.c for more information.
 *
 * ------------------------------------------------------------------------
 *
 * Copyright (c) 2010-2023, Salvatore Sanfilippo <antirez at gmail dot com>
 * Copyright (c) 2010-2013, Pieter Noordhuis <pcnoordhuis at gmail dot com>
 *
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met:
 *
 *  *  Redistributions of source code must retain the above copyright
 *     notice, this list of conditions and the following disclaimer.
 *
 *  *  Redistributions in binary form must reproduce the above copyright
 *     notice, this list of conditions and the following disclaimer in the
 *     documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#ifndef __LINENOISE_H
#define __LINENOISE_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h> /* For size_t. */

extern char* linenoiseEditMore;
/* Returned by linenoise() when the idle callback called linenoiseInterrupt():
 * the line was not submitted, and linenoiseInterruptedDraft() holds it. */
extern char* linenoiseInterrupted;
void linenoiseInterrupt(void);
const char* linenoiseInterruptedDraft(void);

/* The linenoiseState structure represents the state during line editing.
 * We pass this state to functions implementing specific editing
 * functionalities. */
struct linenoiseState {
    int pending_byte;
    int bracketed_paste;
    size_t paste_start;    /* Cursor offset where the active bracketed paste began. */
    int in_completion;     /* The user pressed TAB and we are now in completion
                            * mode, so input is handled by completeLine(). */
    size_t completion_idx; /* Index of next completion to propose. */
    int ifd;               /* Terminal stdin file descriptor. */
    int ofd;               /* Terminal stdout file descriptor. */
    char* buf;             /* Edited line buffer. */
    size_t buflen;         /* Edited line buffer size. */
    const char* prompt;    /* Prompt to display. */
    size_t plen;           /* Prompt length. */
    size_t pos;            /* Current cursor position. */
    size_t oldpos;         /* Previous refresh cursor position. */
    size_t len;            /* Current edited line length. */
    size_t cols;           /* Number of columns in terminal. */
    size_t rendered_cols;  /* Width used by the last visible refresh. */
    size_t rendered_len;   /* Buffer length used by that refresh. */
    size_t rendered_pos;   /* Cursor position used by that refresh. */
    size_t oldrows;        /* Rows used by last refrehsed line (multiline mode) */
    int oldrpos;           /* Cursor row from last refresh (for multiline clearing). */
    int history_index;     /* The history index we are currently editing. */
};

typedef struct linenoiseCompletions {
    size_t len;
    char** cvec;
} linenoiseCompletions;

/* Non blocking API. */
int linenoiseEditStart(struct linenoiseState* l, int stdin_fd, int stdout_fd, char* buf, size_t buflen, const char* prompt);
char* linenoiseEditFeed(struct linenoiseState* l);
char* linenoiseEditFeedChar(struct linenoiseState* l, char byte);
typedef void(linenoiseWriteObserver)(const char*, size_t);
void linenoiseSetWriteObserver(linenoiseWriteObserver* observer);
int linenoiseQueryCursorRow(int timeout_ms);
int linenoisePendingInput(void);
int linenoiseInputRoom(void);
int linenoiseBufferInput(const char* data, size_t size);
int linenoisePrependInput(const char* data, size_t size);
int linenoiseReadInput(char* data, size_t size);
typedef void(linenoiseOutputCallback)(const char*, size_t);
void linenoiseSetOutputCallback(linenoiseOutputCallback* callback);
typedef void(linenoisePageCallback)(int direction);
void linenoiseSetPageCallback(linenoisePageCallback* callback);
typedef void(linenoiseWheelCallback)(int direction);
void linenoiseSetWheelCallback(linenoiseWheelCallback* callback);
typedef void(linenoiseMouseCallback)(int button, int x, int y, int pressed);
void linenoiseSetMouseCallback(linenoiseMouseCallback* callback);
size_t linenoiseDisplayWidth(const char* text, size_t length);
void linenoiseSetInitialText(const char* text);
void linenoiseSetInitialPaste(int active);
void linenoiseSetContinuousMode(int active);
typedef char*(linenoiseEditorCallback)(const char* text);
void linenoiseSetEditorCallback(linenoiseEditorCallback* callback);
/* Host-owned paste and protected spans; the editor has no image/storage policy. */
typedef char*(linenoisePasteCallback)(const char* text, size_t available);
typedef char*(linenoiseTextPasteCallback)(const char* draft, size_t paste_start, size_t paste_end, size_t* replace_start,
                                          size_t* replace_end);
typedef char*(linenoiseSubmitCallback)(const char* text);
typedef int(linenoiseSpanCallback)(const char* text, size_t length, size_t position, size_t* start, size_t* end);
void linenoiseSetPasteCallback(linenoisePasteCallback* callback);
void linenoiseSetTextPasteCallback(linenoiseTextPasteCallback* callback);
void linenoiseSetSubmitCallback(linenoiseSubmitCallback* callback);
void linenoiseSetSpanCallback(linenoiseSpanCallback* callback);
void linenoiseEditStop(struct linenoiseState* l);
void linenoiseHide(struct linenoiseState* l);
/* Consume a resize notification without rewriting the editor or transcript. */
int linenoiseTakeResize(void);
void linenoiseShow(struct linenoiseState* l);

/* Blocking API. Idle work runs on the editing thread, never a worker. */
typedef void(linenoiseIdleCallback)(struct linenoiseState*);
void linenoiseSetIdleCallback(linenoiseIdleCallback* callback);
char* linenoise(const char* prompt);
void linenoiseFree(void* ptr);

/* Completion API. */
typedef void(linenoiseCompletionCallback)(const char*, linenoiseCompletions*);
typedef char*(linenoiseHintsCallback)(const char*, int* color, int* bold);
typedef void(linenoiseFreeHintsCallback)(void*);
void linenoiseSetCompletionCallback(linenoiseCompletionCallback*);
void linenoiseSetHintsCallback(linenoiseHintsCallback*);
void linenoiseSetFreeHintsCallback(linenoiseFreeHintsCallback*);
void linenoiseAddCompletion(linenoiseCompletions*, const char*);

/* History API. */
void linenoiseHistoryClear(void);
int linenoiseHistoryAdd(const char* line);
int linenoiseHistorySetMaxLen(int len);
int linenoiseHistorySave(const char* filename);
int linenoiseHistoryLoad(const char* filename);

/* Other utilities. */
void linenoiseClearScreen(void);
void linenoiseSetMultiLine(int ml);
void linenoisePrintKeyCodes(void);
void linenoiseMaskModeEnable(void);
void linenoiseMaskModeDisable(void);
int linenoiseCtrlCPending(void); /* 1 if first Ctrl+C was pressed within the last 3s */

#ifdef __cplusplus
}
#endif

#endif /* __LINENOISE_H */
