/* linenoise.c -- guerrilla line editing library against the idea that a
 * line editing lib needs to be 20,000 lines of C code.
 *
 * You can find the latest source code at:
 *
 *   http://github.com/antirez/linenoise
 *
 * Does a number of crazy assumptions that happen to be true in 99.9999% of
 * the 2010 UNIX computers around.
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
 *
 * ------------------------------------------------------------------------
 *
 * References:
 * - http://invisible-island.net/xterm/ctlseqs/ctlseqs.html
 * - http://www.3waylabs.com/nw/WWW/products/wizcon/vt220.html
 *
 * Todo list:
 * - Filter bogus Ctrl+<char> combinations.
 * - Win32 support
 *
 * Bloat:
 * - History search like Ctrl+r in readline?
 *
 * List of escape sequences used by this program, we do everything just
 * with three sequences. In order to be so cheap we may have some
 * flickering effect with some slow terminal, but the lesser sequences
 * the more compatible.
 *
 * EL (Erase Line)
 *    Sequence: ESC [ n K
 *    Effect: if n is 0 or missing, clear from cursor to end of line
 *    Effect: if n is 1, clear from beginning of line to cursor
 *    Effect: if n is 2, clear entire line
 *
 * CUF (CUrsor Forward)
 *    Sequence: ESC [ n C
 *    Effect: moves cursor forward n chars
 *
 * CUB (CUrsor Backward)
 *    Sequence: ESC [ n D
 *    Effect: moves cursor backward n chars
 *
 * The following is used to get the terminal width if getting
 * the width with the TIOCGWINSZ ioctl fails
 *
 * DSR (Device Status Report)
 *    Sequence: ESC [ 6 n
 *    Effect: reports the current cusor position as ESC [ n ; m R
 *            where n is the row and m is the column
 *
 * When multi line mode is enabled, we also use an additional escape
 * sequence. However multi line editing is disabled by default.
 *
 * CUU (Cursor Up)
 *    Sequence: ESC [ n A
 *    Effect: moves cursor up of n chars.
 *
 * CUD (Cursor Down)
 *    Sequence: ESC [ n B
 *    Effect: moves cursor down of n chars.
 *
 * When linenoiseClearScreen() is called, two additional escape sequences
 * are used in order to clear the screen and position the cursor at home
 * position.
 *
 * CUP (Cursor position)
 *    Sequence: ESC [ H
 *    Effect: moves the cursor to upper left corner
 *
 * ED (Erase display)
 *    Sequence: ESC [ 2 J
 *    Effect: clear the whole screen
 *
 */

#include "linenoise.h"
#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define LINENOISE_DEFAULT_HISTORY_MAX_LEN 100
#define LINENOISE_MAX_LINE 65536
static char* unsupported_term[] = {"dumb", "cons25", "emacs", NULL};
static linenoiseCompletionCallback* completionCallback = NULL;
static linenoiseHintsCallback* hintsCallback = NULL;
static linenoiseFreeHintsCallback* freeHintsCallback = NULL;
static linenoiseIdleCallback* idleCallback = NULL;
void linenoiseSetIdleCallback(linenoiseIdleCallback* callback) {
    idleCallback = callback;
}
static char* linenoiseNoTTY(void);
static void refreshLineWithCompletion(struct linenoiseState* ls, linenoiseCompletions* lc, int flags);
static void refreshLineWithFlags(struct linenoiseState* l, int flags);

static struct termios orig_termios; /* In order to restore at exit.*/
static linenoiseWriteObserver* writeObserver = NULL;
void linenoiseSetWriteObserver(linenoiseWriteObserver* observer) {
    writeObserver = observer;
}
static ssize_t linenoiseWrite(int fd, const void* data, size_t size) {
    const ssize_t result = write(fd, data, size);
    if (result > 0 && fd == STDOUT_FILENO && writeObserver)
        writeObserver(data, (size_t)result);
    return result;
}
/* Bytes typed during a bounded cursor query retain their original order. */
static char queryInput[512];
static size_t queryInputStart = 0, queryInputLen = 0;
int linenoisePendingInput(void) {
    return (int)queryInputLen;
}
int linenoiseInputRoom(void) {
    return (int)(sizeof(queryInput) - queryInputLen);
}
int linenoiseBufferInput(const char* data, size_t size) {
    if (size > sizeof(queryInput) - queryInputLen)
        return 0;
    if (queryInputStart)
        memmove(queryInput, queryInput + queryInputStart, queryInputLen);
    queryInputStart = 0;
    memcpy(queryInput + queryInputLen, data, size);
    queryInputLen += size;
    return 1;
}
int linenoisePrependInput(const char* data, size_t size) {
    if (size > sizeof(queryInput) - queryInputLen)
        return 0;
    memmove(queryInput + size, queryInput + queryInputStart, queryInputLen);
    memcpy(queryInput, data, size);
    queryInputStart = 0;
    queryInputLen += size;
    return 1;
}

static ssize_t linenoiseRead(int fd, void* data, size_t size) {
    if (fd == STDIN_FILENO && queryInputLen) {
        const size_t count = size < queryInputLen ? size : queryInputLen;
        memcpy(data, queryInput + queryInputStart, count);
        queryInputStart += count;
        queryInputLen -= count;
        if (!queryInputLen)
            queryInputStart = 0;
        return (ssize_t)count;
    }
    return read(fd, data, size);
}
int linenoiseReadInput(char* data, size_t size) {
    return (int)linenoiseRead(STDIN_FILENO, data, size);
}
int linenoiseQueryCursorRow(int timeout_ms) {
    if (queryInputLen || !isatty(STDIN_FILENO))
        return -1;
    char bytes[512];
    size_t used = 0;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    const long long deadline = (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000 + timeout_ms;
    if (linenoiseWrite(STDOUT_FILENO, "\033[6n", 4) != 4)
        return -1;
    while (used < sizeof(bytes) - 1) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        long long remaining = deadline - ((long long)now.tv_sec * 1000 + now.tv_nsec / 1000000);
        if (remaining <= 0)
            break;
        fd_set ready;
        FD_ZERO(&ready);
        FD_SET(STDIN_FILENO, &ready);
        struct timeval timeout = {remaining / 1000, (remaining % 1000) * 1000};
        const int available = select(STDIN_FILENO + 1, &ready, NULL, NULL, &timeout);
        if (available < 0 && errno == EINTR)
            continue;
        if (available <= 0 || read(STDIN_FILENO, bytes + used, 1) != 1)
            break;
        bytes[++used] = '\0';
        if (bytes[used - 1] != 'R')
            continue;
        for (size_t start = 0; start + 2 < used; ++start) {
            int row, column, length = 0;
            if (bytes[start] != 27 || bytes[start + 1] != '[')
                continue;
            if (sscanf(bytes + start + 2, "%d;%dR%n", &row, &column, &length) == 2 && length && start + 2 + (size_t)length == used &&
                row > 0 && column > 0) {
                memcpy(queryInput, bytes, start);
                queryInputStart = 0;
                queryInputLen = start;
                return row;
            }
        }
    }
    memcpy(queryInput, bytes, used);
    queryInputStart = 0;
    queryInputLen = used;
    return -1;
}
static linenoiseOutputCallback* outputCallback = NULL;
static linenoisePageCallback* pageCallback = NULL;
static linenoiseWheelCallback* wheelCallback = NULL;
static linenoiseMouseCallback* mouseCallback = NULL;
void linenoiseSetWheelCallback(linenoiseWheelCallback* callback) {
    wheelCallback = callback;
}
void linenoiseSetMouseCallback(linenoiseMouseCallback* callback) {
    mouseCallback = callback;
}
void linenoiseSetPageCallback(linenoisePageCallback* callback) {
    pageCallback = callback;
}
void linenoiseSetOutputCallback(linenoiseOutputCallback* callback) {
    outputCallback = callback;
}
static int maskmode = 0;          /* Show "***" instead of input. For passwords. */
static int rawmode = 0;           /* For atexit() function to check if restore is needed*/
static int mlmode = 0;            /* Multi line mode. Default is single line. */
static int submitting = 0;        /* Set during the Enter final-refresh to use submitted color. */
static int atexit_registered = 0; /* Register atexit just 1 time. */
static int history_max_len = LINENOISE_DEFAULT_HISTORY_MAX_LEN;
static int history_len = 0;
static char** history = NULL;

/* Ctrl+C double-press-to-exit state. */
static char* initial_text = NULL;
static int initial_paste = 0;
static int continuous_mode = 0;
void linenoiseSetInitialPaste(int active) {
    initial_paste = active;
}
static linenoiseEditorCallback* editorCallback = NULL;
void linenoiseSetInitialText(const char* text) {
    free(initial_text);
    initial_text = text ? strdup(text) : NULL;
}
void linenoiseSetEditorCallback(linenoiseEditorCallback* callback) {
    editorCallback = callback;
}
static linenoisePasteCallback* pasteCallback = NULL;
static linenoiseTextPasteCallback* textPasteCallback = NULL;
static linenoiseSubmitCallback* submitCallback = NULL;
static linenoiseSpanCallback* spanCallback = NULL;
void linenoiseSetPasteCallback(linenoisePasteCallback* callback) {
    pasteCallback = callback;
}
void linenoiseSetTextPasteCallback(linenoiseTextPasteCallback* callback) {
    textPasteCallback = callback;
}
void linenoiseSetSubmitCallback(linenoiseSubmitCallback* callback) {
    submitCallback = callback;
}
void linenoiseSetSpanCallback(linenoiseSpanCallback* callback) {
    spanCallback = callback;
}
static int protectedSpan(struct linenoiseState* l, size_t position, size_t* start, size_t* end) {
    return spanCallback && position < l->len && spanCallback(l->buf, l->len, position, start, end) && *start <= position &&
           *end > position && *end <= l->len;
}

static int ctrl_c_pending = 0;
static time_t ctrl_c_time = 0;

/* Resize handling. */
static volatile sig_atomic_t gotResize = 0;
static struct sigaction prevWinchAction;
static int winchHandlerInstalled = 0;

int linenoiseCtrlCPending(void) {
    if (!ctrl_c_pending)
        return 0;
    if ((time(NULL) - ctrl_c_time) >= 3) {
        ctrl_c_pending = 0;
        return 0;
    }
    return 1;
}

static void handleWinchSignal(int sig) {
    (void)sig;
    gotResize = 1;
}

static void installWinchHandler(void) {
    struct sigaction sa;

    if (winchHandlerInstalled)
        return;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handleWinchSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;

    if (sigaction(SIGWINCH, &sa, &prevWinchAction) == 0)
        winchHandlerInstalled = 1;
}

static void restoreWinchHandler(void) {
    if (!winchHandlerInstalled)
        return;

    sigaction(SIGWINCH, &prevWinchAction, NULL);
    winchHandlerInstalled = 0;
    gotResize = 0;
}

/* =========================== UTF-8 support ================================ */

/* Return the number of bytes that compose the UTF-8 character starting at
 * 'c'. This function assumes a valid UTF-8 encoding and handles the four
 * standard byte patterns:
 *   0xxxxxxx -> 1 byte (ASCII)
 *   110xxxxx -> 2 bytes
 *   1110xxxx -> 3 bytes
 *   11110xxx -> 4 bytes */
static int utf8ByteLen(char c) {
    unsigned char uc = (unsigned char)c;
    if ((uc & 0x80) == 0)
        return 1; /* 0xxxxxxx: ASCII */
    if ((uc & 0xE0) == 0xC0)
        return 2; /* 110xxxxx: 2-byte seq */
    if ((uc & 0xF0) == 0xE0)
        return 3; /* 1110xxxx: 3-byte seq */
    if ((uc & 0xF8) == 0xF0)
        return 4; /* 11110xxx: 4-byte seq */
    return 1;     /* Fallback for invalid encoding, treat as single byte. */
}

/* Decode a UTF-8 sequence starting at 's' into a Unicode codepoint.
 * Returns the codepoint value. Assumes valid UTF-8 encoding. */
static uint32_t utf8DecodeChar(const char* s, size_t* len) {
    unsigned char* p = (unsigned char*)s;
    uint32_t cp;

    if ((*p & 0x80) == 0) {
        *len = 1;
        return *p;
    } else if ((*p & 0xE0) == 0xC0) {
        *len = 2;
        cp = (*p & 0x1F) << 6;
        cp |= (p[1] & 0x3F);
        return cp;
    } else if ((*p & 0xF0) == 0xE0) {
        *len = 3;
        cp = (*p & 0x0F) << 12;
        cp |= (p[1] & 0x3F) << 6;
        cp |= (p[2] & 0x3F);
        return cp;
    } else if ((*p & 0xF8) == 0xF0) {
        *len = 4;
        cp = (*p & 0x07) << 18;
        cp |= (p[1] & 0x3F) << 12;
        cp |= (p[2] & 0x3F) << 6;
        cp |= (p[3] & 0x3F);
        return cp;
    }
    *len = 1;
    return *p; /* Fallback for invalid sequences. */
}

/* Check if codepoint is a variation selector (emoji style modifiers). */
static int isVariationSelector(uint32_t cp) {
    return cp == 0xFE0E || cp == 0xFE0F; /* Text/emoji style */
}

/* Check if codepoint is a skin tone modifier. */
static int isSkinToneModifier(uint32_t cp) {
    return cp >= 0x1F3FB && cp <= 0x1F3FF;
}

/* Check if codepoint is Zero Width Joiner. */
static int isZWJ(uint32_t cp) {
    return cp == 0x200D;
}

/* Check if codepoint is a Regional Indicator (for flag emoji). */
static int isRegionalIndicator(uint32_t cp) {
    return cp >= 0x1F1E6 && cp <= 0x1F1FF;
}

/* Check if codepoint is a combining mark or other zero-width character. */
static int isCombiningMark(uint32_t cp) {
    return (cp >= 0x0300 && cp <= 0x036F) || /* Combining Diacriticals */
           (cp >= 0x1AB0 && cp <= 0x1AFF) || /* Combining Diacriticals Extended */
           (cp >= 0x1DC0 && cp <= 0x1DFF) || /* Combining Diacriticals Supplement */
           (cp >= 0x20D0 && cp <= 0x20FF) || /* Combining Diacriticals for Symbols */
           (cp >= 0xFE20 && cp <= 0xFE2F);   /* Combining Half Marks */
}

/* Check if codepoint extends the previous character (doesn't start a new grapheme). */
static int isGraphemeExtend(uint32_t cp) {
    return isVariationSelector(cp) || isSkinToneModifier(cp) || isZWJ(cp) || isCombiningMark(cp);
}

/* Decode the UTF-8 codepoint ending at position 'pos' (exclusive) and
 * return its value. Also sets *cplen to the byte length of the codepoint. */
static uint32_t utf8DecodePrev(const char* buf, size_t pos, size_t* cplen) {
    if (pos == 0) {
        *cplen = 0;
        return 0;
    }
    /* Scan backwards to find the start byte. */
    size_t i = pos;
    do {
        i--;
    } while (i > 0 && (pos - i) < 4 && ((unsigned char)buf[i] & 0xC0) == 0x80);
    *cplen = pos - i;
    size_t dummy;
    return utf8DecodeChar(buf + i, &dummy);
}

/* Given a buffer and a position, return the byte length of the grapheme
 * cluster before that position. A grapheme cluster includes:
 * - The base character
 * - Any following variation selectors, skin tone modifiers
 * - ZWJ sequences (emoji joined by Zero Width Joiner)
 * - Regional indicator pairs (flag emoji) */
static size_t utf8PrevCharLen(const char* buf, size_t pos) {
    if (pos == 0)
        return 0;

    size_t total = 0;
    size_t curpos = pos;

    /* First, get the last codepoint. */
    size_t cplen;
    uint32_t cp = utf8DecodePrev(buf, curpos, &cplen);
    if (cplen == 0)
        return 0;
    total += cplen;
    curpos -= cplen;

    /* If we're at an extending character, we need to find what it extends.
     * Keep going back through the grapheme cluster. */
    while (curpos > 0) {
        size_t prevlen;
        uint32_t prevcp = utf8DecodePrev(buf, curpos, &prevlen);
        if (prevlen == 0)
            break;

        if (isZWJ(prevcp)) {
            /* ZWJ joins two emoji. Include the ZWJ and continue to get
             * the preceding character. */
            total += prevlen;
            curpos -= prevlen;
            /* Now get the character before ZWJ. */
            prevcp = utf8DecodePrev(buf, curpos, &prevlen);
            if (prevlen == 0)
                break;
            total += prevlen;
            curpos -= prevlen;
            cp = prevcp;
            continue; /* Check if there's more extending before this. */
        } else if (isGraphemeExtend(cp)) {
            /* Current cp is an extending character; include previous. */
            total += prevlen;
            curpos -= prevlen;
            cp = prevcp;
            continue;
        } else if (isRegionalIndicator(cp) && isRegionalIndicator(prevcp)) {
            /* Two regional indicators form a flag. But we need to be careful:
             * flags are always pairs, so only join if we're at an even boundary.
             * For simplicity, just join one pair. */
            total += prevlen;
            curpos -= prevlen;
            break;
        } else {
            /* No more extending; we've found the start of the cluster. */
            break;
        }
    }

    return total;
}

/* Given a buffer, position and total length, return the byte length of the
 * grapheme cluster at the current position. */
static size_t utf8NextCharLen(const char* buf, size_t pos, size_t len) {
    if (pos >= len)
        return 0;

    size_t total = 0;
    size_t curpos = pos;

    /* Get the first codepoint. */
    size_t cplen;
    uint32_t cp = utf8DecodeChar(buf + curpos, &cplen);
    total += cplen;
    curpos += cplen;

    int isRI = isRegionalIndicator(cp);

    /* Consume any extending characters that follow. */
    while (curpos < len) {
        size_t nextlen;
        uint32_t nextcp = utf8DecodeChar(buf + curpos, &nextlen);

        if (isZWJ(nextcp) && curpos + nextlen < len) {
            /* ZWJ: include it and the following character. */
            total += nextlen;
            curpos += nextlen;
            /* Get the character after ZWJ. */
            nextcp = utf8DecodeChar(buf + curpos, &nextlen);
            total += nextlen;
            curpos += nextlen;
            continue; /* Check for more extending after the joined char. */
        } else if (isGraphemeExtend(nextcp)) {
            /* Variation selector, skin tone, combining mark, etc. */
            total += nextlen;
            curpos += nextlen;
            continue;
        } else if (isRI && isRegionalIndicator(nextcp)) {
            /* Second regional indicator for a flag pair. */
            total += nextlen;
            curpos += nextlen;
            isRI = 0; /* Only pair once. */
            continue;
        } else {
            break;
        }
    }

    return total;
}

/* Return the display width of a Unicode codepoint. This is a heuristic
 * that works for most common cases:
 * - Control chars and zero-width: 0 columns
 * - Grapheme-extending chars (VS, skin tone, ZWJ): 0 columns
 * - ASCII printable: 1 column
 * - Wide chars (CJK, emoji, fullwidth): 2 columns
 * - Everything else: 1 column
 *
 * This is not a full wcwidth() implementation, but a minimal heuristic
 * that handles emoji and CJK characters reasonably well. */
static int utf8CharWidth(uint32_t cp) {
    /* Control characters and combining marks: zero width. */
    if (cp < 32 || (cp >= 0x7F && cp < 0xA0))
        return 0;
    if (isCombiningMark(cp))
        return 0;

    /* Grapheme-extending characters: zero width.
     * These modify the preceding character rather than taking space. */
    if (isVariationSelector(cp))
        return 0;
    if (isSkinToneModifier(cp))
        return 0;
    if (isZWJ(cp))
        return 0;

    /* Wide character ranges - these display as 2 columns:
     * - CJK Unified Ideographs and Extensions
     * - Fullwidth forms
     * - Various emoji ranges */
    if (cp >= 0x1100 && (cp <= 0x115F ||                                   /* Hangul Jamo */
                         cp == 0x2329 || cp == 0x232A ||                   /* Angle brackets */
                         (cp >= 0x231A && cp <= 0x231B) ||                 /* Watch, Hourglass */
                         (cp >= 0x23E9 && cp <= 0x23F3) ||                 /* Various symbols */
                         (cp >= 0x23F8 && cp <= 0x23FA) ||                 /* Various symbols */
                         (cp >= 0x25AA && cp <= 0x25AB) ||                 /* Small squares */
                         (cp >= 0x25B6 && cp <= 0x25C0) ||                 /* Play/reverse buttons */
                         (cp >= 0x25FB && cp <= 0x25FE) ||                 /* Squares */
                         (cp >= 0x2600 && cp <= 0x26FF) ||                 /* Misc Symbols (sun, cloud, etc) */
                         (cp >= 0x2700 && cp <= 0x27BF) ||                 /* Dingbats (❤, ✂, etc) */
                         (cp >= 0x2934 && cp <= 0x2935) ||                 /* Arrows */
                         (cp >= 0x2B05 && cp <= 0x2B07) ||                 /* Arrows */
                         (cp >= 0x2B1B && cp <= 0x2B1C) ||                 /* Squares */
                         cp == 0x2B50 || cp == 0x2B55 ||                   /* Star, circle */
                         (cp >= 0x2E80 && cp <= 0xA4CF && cp != 0x303F) || /* CJK ... Yi */
                         (cp >= 0xAC00 && cp <= 0xD7A3) ||                 /* Hangul Syllables */
                         (cp >= 0xF900 && cp <= 0xFAFF) ||                 /* CJK Compatibility Ideographs */
                         (cp >= 0xFE10 && cp <= 0xFE1F) ||                 /* Vertical forms */
                         (cp >= 0xFE30 && cp <= 0xFE6F) ||                 /* CJK Compatibility Forms */
                         (cp >= 0xFF00 && cp <= 0xFF60) ||                 /* Fullwidth Forms */
                         (cp >= 0xFFE0 && cp <= 0xFFE6) ||                 /* Fullwidth Signs */
                         (cp >= 0x1F1E6 && cp <= 0x1F1FF) ||               /* Regional Indicators (flags) */
                         (cp >= 0x1F300 && cp <= 0x1F64F) ||               /* Misc Symbols and Emoticons */
                         (cp >= 0x1F680 && cp <= 0x1F6FF) ||               /* Transport and Map Symbols */
                         (cp >= 0x1F900 && cp <= 0x1F9FF) ||               /* Supplemental Symbols */
                         (cp >= 0x1FA00 && cp <= 0x1FAFF) ||               /* Chess, Extended-A */
                         (cp >= 0x20000 && cp <= 0x2FFFF)))                /* CJK Extension B and beyond */
        return 2;

    return 1; /* Default: single width */
}

/* If s[] points at an ANSI CSI escape sequence (e.g. a color change like
 * ESC [ 1 ; 32 m), return its length in bytes. Otherwise return 0.
 *
 * The caller must have already verified that s[0] == ESC (0x1b). The
 * sequence layout follows ECMA-48: ESC '[' , parameter bytes (0x30-0x3f),
 * intermediate bytes (0x20-0x2f), and a final byte (0x40-0x7e). */
static size_t ansiEscapeLen(const char* s, size_t len) {
    size_t i;
    if (len < 2 || s[1] != '[')
        return 0;
    i = 2;
    while (i < len && (unsigned char)s[i] >= 0x30 && (unsigned char)s[i] <= 0x3f)
        i++;
    while (i < len && (unsigned char)s[i] >= 0x20 && (unsigned char)s[i] <= 0x2f)
        i++;
    if (i >= len || (unsigned char)s[i] < 0x40 || (unsigned char)s[i] > 0x7e)
        return 0;
    return i + 1;
}

/* Calculate the display width of a UTF-8 string of 'len' bytes.
 * This is used for cursor positioning in the terminal.
 * Handles grapheme clusters: characters joined by ZWJ contribute 0 width
 * after the first character in the sequence.
 * ANSI CSI escape sequences (e.g. color codes in the prompt) are treated
 * as zero-width. */
static size_t utf8StrWidth(const char* s, size_t len) {
    size_t width = 0;
    size_t i = 0;
    int after_zwj = 0; /* Track if previous char was ZWJ */

    while (i < len) {
        size_t clen;
        uint32_t cp = utf8DecodeChar(s + i, &clen);

        /* Skip ANSI CSI escape sequences entirely: they produce no
         * glyph, so they must not contribute to the display width.
         * Checked before the ZWJ state so a stray ZWJ immediately
         * followed by ESC cannot swallow the ESC byte. */
        if (cp == 0x1b) {
            size_t skip = ansiEscapeLen(s + i, len - i);
            if (skip > 0) {
                i += skip;
                continue;
            }
        }

        if (after_zwj) {
            /* Character after ZWJ: don't add width, it's joined.
             * But do check for extending chars after it. */
            after_zwj = 0;
        } else {
            width += utf8CharWidth(cp);
        }

        /* Check if this is a ZWJ - next char will be joined. */
        if (isZWJ(cp)) {
            after_zwj = 1;
        }

        i += clen;
    }
    return width;
}

/* Return the display width of a single UTF-8 character at position 's'. */
static int utf8SingleCharWidth(const char* s, size_t len) {
    if (len == 0)
        return 0;
    size_t clen;
    uint32_t cp = utf8DecodeChar(s, &clen);
    return utf8CharWidth(cp);
}

enum KEY_ACTION {
    KEY_NULL = 0,   /* NULL */
    CTRL_A = 1,     /* Ctrl+a */
    CTRL_B = 2,     /* Ctrl-b */
    CTRL_C = 3,     /* Ctrl-c */
    CTRL_D = 4,     /* Ctrl-d */
    CTRL_E = 5,     /* Ctrl-e */
    CTRL_F = 6,     /* Ctrl-f */
    CTRL_H = 8,     /* Ctrl-h */
    TAB = 9,        /* Tab */
    CTRL_K = 11,    /* Ctrl+k */
    CTRL_L = 12,    /* Ctrl+l */
    ENTER = 13,     /* Enter */
    CTRL_N = 14,    /* Ctrl-n */
    CTRL_P = 16,    /* Ctrl-p */
    CTRL_T = 20,    /* Ctrl-t */
    CTRL_U = 21,    /* Ctrl+u */
    CTRL_W = 23,    /* Ctrl+w */
    ESC = 27,       /* Escape */
    BACKSPACE = 127 /* Backspace */
};

static void linenoiseAtExit(void);
int linenoiseHistoryAdd(const char* line);
#define REFRESH_CLEAN (1 << 0)                      // Clean the old prompt from the screen
#define REFRESH_WRITE (1 << 1)                      // Rewrite the prompt on the screen.
#define REFRESH_ALL (REFRESH_CLEAN | REFRESH_WRITE) // Do both.
static void refreshLine(struct linenoiseState* l);

/* Debugging macro. */
#if 0
FILE *lndebug_fp = NULL;
#    define lndebug(...)                                                                                                     \
        do {                                                                                                                 \
            if (lndebug_fp == NULL) {                                                                                        \
                lndebug_fp = fopen("/tmp/lndebug.txt", "a");                                                                 \
                fprintf(lndebug_fp, "[%d %d %d] p: %d, rows: %d, rpos: %d, max: %d, oldmax: %d\n", (int)l->len, (int)l->pos, \
                        (int)l->oldpos, plen, rows, rpos, (int)l->oldrows, old_rows);                                        \
            }                                                                                                                \
            fprintf(lndebug_fp, ", " __VA_ARGS__);                                                                           \
            fflush(lndebug_fp);                                                                                              \
        } while (0)
#else
#    define lndebug(fmt, ...)
#endif

/* ======================= Low level terminal handling ====================== */

/* Enable "mask mode". When it is enabled, instead of the input that
 * the user is typing, the terminal will just display a corresponding
 * number of asterisks, like "****". This is useful for passwords and other
 * secrets that should not be displayed. */
void linenoiseMaskModeEnable(void) {
    maskmode = 1;
}

/* Disable mask mode. */
void linenoiseMaskModeDisable(void) {
    maskmode = 0;
}

/* Set if to use or not the multi line mode. */
void linenoiseSetMultiLine(int ml) {
    mlmode = ml;
}

/* Return true if the terminal name is in the list of terminals we know are
 * not able to understand basic escape sequences. */
static int isUnsupportedTerm(void) {
    char* term = getenv("TERM");
    int j;

    if (term == NULL)
        return 0;
    for (j = 0; unsupported_term[j]; j++)
        if (!strcasecmp(term, unsupported_term[j]))
            return 1;
    return 0;
}

/* Raw mode: 1960 magic shit. */
static int enableRawMode(int fd) {
    struct termios raw;

    /* Test mode: when LINENOISE_ASSUME_TTY is set, skip terminal setup.
     * This allows testing via pipes without a real terminal. */
    if (getenv("LINENOISE_ASSUME_TTY")) {
        rawmode = 1;
        return 0;
    }

    if (rawmode)
        return 0;
    if (!isatty(STDIN_FILENO))
        goto fatal;
    if (!atexit_registered) {
        atexit(linenoiseAtExit);
        atexit_registered = 1;
    }
    if (tcgetattr(fd, &orig_termios) == -1)
        goto fatal;

    raw = orig_termios; /* modify the original mode */
    /* input modes: no break, no CR to NL, no parity check, no strip char,
     * no start/stop output control. */
    raw.c_iflag &= ~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    /* Keep newline-to-CRLF output while input remains raw for the composer. */
    raw.c_oflag |= OPOST | ONLCR;
    /* control modes - set 8 bit chars */
    raw.c_cflag |= (CS8);
    /* local modes - choing off, canonical off, no extended functions,
     * no signal chars (^Z,^C) */
    raw.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG);
    /* control chars - set return condition: min number of bytes and timer.
     * We want read to return every single byte, without timeout. */
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0; /* 1 byte, no timer */

    /* put terminal in raw mode after flushing */
    if (tcsetattr(fd, TCSANOW, &raw) < 0)
        goto fatal;
    rawmode = 1;
    return 0;

fatal:
    errno = ENOTTY;
    return -1;
}

static void disableRawMode(int fd) {
    /* Test mode: nothing to restore. */
    if (getenv("LINENOISE_ASSUME_TTY")) {
        rawmode = 0;
        return;
    }
    /* Don't even check the return value as it's too late. */
    if (rawmode && tcsetattr(fd, TCSANOW, &orig_termios) != -1)
        rawmode = 0;
}

/* Terminal size must never depend on input: some PTYs initially report zero
 * columns and do not answer cursor queries. Use a safe width until resize. */
static int getColumns(int ifd, int ofd) {
    struct winsize ws;
    char* cols_env = getenv("LINENOISE_COLS");
    if (cols_env) {
        int cols = atoi(cols_env);
        if (cols > 0)
            return cols;
    }
    if (ioctl(ofd, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0)
        return ws.ws_col;
    if (ifd != ofd && ioctl(ifd, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0)
        return ws.ws_col;
    return 80;
}

/* Clear the screen. Used to handle ctrl+l */
void linenoiseClearScreen(void) {
    if (linenoiseWrite(STDOUT_FILENO, "\x1b[H\x1b[2J", 7) <= 0) {
        /* nothing to do, just to avoid warning. */
    }
}

/* Beep, used for completion when there is nothing to complete or when all
 * the choices were already shown. */
static void linenoiseBeep(void) {
    fprintf(stderr, "\x7");
    fflush(stderr);
}

/* ============================== Completion ================================ */

/* Free a list of completion option populated by linenoiseAddCompletion(). */
static void freeCompletions(linenoiseCompletions* lc) {
    size_t i;
    for (i = 0; i < lc->len; i++)
        free(lc->cvec[i]);
    if (lc->cvec != NULL)
        free(lc->cvec);
}

/* Called by completeLine() and linenoiseShow() to render the current
 * edited line with the proposed completion. If the current completion table
 * is already available, it is passed as second argument, otherwise the
 * function will use the callback to obtain it.
 *
 * Flags are the same as refreshLine*(), that is REFRESH_* macros. */
static void refreshLineWithCompletion(struct linenoiseState* ls, linenoiseCompletions* lc, int flags) {
    /* Obtain the table of completions if the caller didn't provide one. */
    linenoiseCompletions ctable = {0, NULL};
    if (lc == NULL) {
        completionCallback(ls->buf, &ctable);
        lc = &ctable;
    }

    /* Show the edited line with completion if possible, or just refresh. */
    if (ls->completion_idx < lc->len) {
        struct linenoiseState saved = *ls;
        ls->len = ls->pos = strlen(lc->cvec[ls->completion_idx]);
        ls->buf = lc->cvec[ls->completion_idx];
        refreshLineWithFlags(ls, flags);
        ls->len = saved.len;
        ls->pos = saved.pos;
        ls->buf = saved.buf;
    } else {
        refreshLineWithFlags(ls, flags);
    }

    /* Free the completions table if needed. */
    if (lc != &ctable)
        freeCompletions(&ctable);
}

/* This is an helper function for linenoiseEdit*() and is called when the
 * user types the <tab> key in order to complete the string currently in the
 * input.
 *
 * The state of the editing is encapsulated into the pointed linenoiseState
 * structure as described in the structure definition.
 *
 * If the function returns non-zero, the caller should handle the
 * returned value as a byte read from the standard input, and process
 * it as usually: this basically means that the function may return a byte
 * read from the termianl but not processed. Otherwise, if zero is returned,
 * the input was consumed by the completeLine() function to navigate the
 * possible completions, and the caller should read for the next characters
 * from stdin. */
static int completeLine(struct linenoiseState* ls, int keypressed) {
    linenoiseCompletions lc = {0, NULL};
    int nwritten;
    char c = keypressed;

    completionCallback(ls->buf, &lc);
    if (lc.len == 0) {
        linenoiseBeep();
        ls->in_completion = 0;
        c = 0;
    } else if (keypressed == 9 && lc.len == 1 && ls->in_completion == 0) {
        nwritten = snprintf(ls->buf, ls->buflen, "%s", lc.cvec[0]);
        ls->len = ls->pos = nwritten;
        ls->in_completion = 0;
        refreshLine(ls);
        c = 0;
    } else {
        switch (c) {
        case 9: /* tab */
            if (ls->in_completion == 0) {
                ls->in_completion = 1;
                ls->completion_idx = 0;
            } else {
                ls->completion_idx = (ls->completion_idx + 1) % (lc.len + 1);
                if (ls->completion_idx == lc.len)
                    linenoiseBeep();
            }
            c = 0;
            break;
        case 27: /* escape */
            /* Re-show original buffer */
            if (ls->completion_idx < lc.len)
                refreshLine(ls);
            ls->in_completion = 0;
            c = 0;
            break;
        default:
            /* Update buffer and return */
            if (ls->completion_idx < lc.len) {
                nwritten = snprintf(ls->buf, ls->buflen, "%s", lc.cvec[ls->completion_idx]);
                ls->len = ls->pos = nwritten;
            }
            ls->in_completion = 0;
            break;
        }

        /* Show completion or original buffer */
        if (ls->in_completion && ls->completion_idx < lc.len) {
            refreshLineWithCompletion(ls, &lc, REFRESH_ALL);
        } else {
            refreshLine(ls);
        }
    }

    freeCompletions(&lc);
    return c; /* Return last read character */
}

/* Register a callback function to be called for tab-completion. */
void linenoiseSetCompletionCallback(linenoiseCompletionCallback* fn) {
    completionCallback = fn;
}

/* Register a hits function to be called to show hits to the user at the
 * right of the prompt. */
void linenoiseSetHintsCallback(linenoiseHintsCallback* fn) {
    hintsCallback = fn;
}

/* Register a function to free the hints returned by the hints callback
 * registered with linenoiseSetHintsCallback(). */
void linenoiseSetFreeHintsCallback(linenoiseFreeHintsCallback* fn) {
    freeHintsCallback = fn;
}

/* This function is used by the callback function registered by the user
 * in order to add completion options given the input string when the
 * user typed <tab>. See the example.c source code for a very easy to
 * understand example. */
void linenoiseAddCompletion(linenoiseCompletions* lc, const char* str) {
    size_t len = strlen(str);
    char *copy, **cvec;

    copy = malloc(len + 1);
    if (copy == NULL)
        return;
    memcpy(copy, str, len + 1);
    cvec = realloc(lc->cvec, sizeof(char*) * (lc->len + 1));
    if (cvec == NULL) {
        free(copy);
        return;
    }
    lc->cvec = cvec;
    lc->cvec[lc->len++] = copy;
}

/* =========================== Line editing ================================= */

/* We define a very simple "append buffer" structure, that is an heap
 * allocated string where we can append to. This is useful in order to
 * write all the escape sequences in a buffer and flush them to the standard
 * output in a single call, to avoid flickering effects. */
struct abuf {
    char* b;
    int len;
};

static void abInit(struct abuf* ab) {
    ab->b = NULL;
    ab->len = 0;
}

static void abAppend(struct abuf* ab, const char* s, int len) {
    char* new = realloc(ab->b, ab->len + len);

    if (new == NULL)
        return;
    memcpy(new + ab->len, s, len);
    ab->b = new;
    ab->len += len;
}

static void abFree(struct abuf* ab) {
    free(ab->b);
}

static int displayRowsForWidth(size_t width, int cols) {
    if (cols <= 0)
        return 1;
    if (width == 0)
        return 1;
    return (int)((width + cols - 1) / cols);
}

static int cursorRowsForWidth(size_t width, int cols) {
    if (cols <= 0)
        return 1;
    return (int)((width + cols) / cols);
}

struct visualPosition {
    int row;
    int col;
    int wrap_pending;
};

static struct visualPosition visualPositionForBuffer(const char* buf, size_t len, size_t limit, size_t first_col, int cols) {
    struct visualPosition pos = {0, (int)first_col, 0};
    size_t i = 0;
    if (cols <= 0)
        cols = 80;
    if (limit > len)
        limit = len;

    while (i < limit) {
        if (buf[i] == '\n') {
            pos.row++;
            pos.col = 0;
            i++;
            continue;
        }

        size_t clen = utf8NextCharLen(buf, i, len);
        int width = utf8SingleCharWidth(buf + i, clen);
        if (width < 0)
            width = 0;
        if (pos.col + width > cols) {
            pos.row++;
            pos.col = 0;
        }
        pos.col += width;
        /* Autowrap is delayed until the next printable character. A CR/LF
         * at the margin cancels that pending wrap and advances only once. */
        i += clen;
    }

    if (pos.col >= cols) {
        pos.row++;
        pos.col = 0;
        pos.wrap_pending = 1;
    }
    return pos;
}

static void abAppendEditableBuffer(struct abuf* ab, const char* buf, size_t len) {
    size_t start = 0;
    for (size_t i = 0; i < len; ++i) {
        if (buf[i] != '\n')
            continue;
        if (i > start)
            abAppend(ab, buf + start, i - start);
        abAppend(ab, "\r\n", 2);
        start = i + 1;
    }
    if (start < len)
        abAppend(ab, buf + start, len - start);
}

static size_t lineStartAt(const char* buf, size_t pos) {
    while (pos > 0 && buf[pos - 1] != '\n')
        pos--;
    return pos;
}

static size_t lineEndAt(const char* buf, size_t len, size_t pos) {
    while (pos < len && buf[pos] != '\n')
        pos++;
    return pos;
}

static size_t displayWidthBetween(const char* buf, size_t start, size_t end) {
    size_t width = 0;
    size_t i = start;
    while (i < end) {
        size_t clen = utf8NextCharLen(buf, i, end);
        int cw = utf8SingleCharWidth(buf + i, clen);
        if (cw > 0)
            width += (size_t)cw;
        i += clen;
    }
    return width;
}

static size_t positionForDisplayColumn(const char* buf, size_t start, size_t end, size_t target_col) {
    size_t width = 0;
    size_t i = start;
    while (i < end) {
        size_t clen = utf8NextCharLen(buf, i, end);
        int cw = utf8SingleCharWidth(buf + i, clen);
        size_t next_width = width + (cw > 0 ? (size_t)cw : 0);
        if (next_width > target_col)
            break;
        width = next_width;
        i += clen;
    }
    return i;
}

struct hintLayout {
    size_t width;
    int wrapped;
};

static struct hintLayout measureHintLayout(struct linenoiseState* l, size_t pwidth, int cols) {
    struct hintLayout layout = {0, 0};
    size_t bufwidth = utf8StrWidth(l->buf, l->len);
    size_t total = pwidth + bufwidth;
    int multilineLayout = mlmode;
    size_t last_used = total % cols;
    size_t hintmaxwidth =
        multilineLayout ? (last_used == 0 ? cols : cols - last_used) : (total < (size_t)cols ? (size_t)cols - total : 0);

    if (!hintsCallback || hintmaxwidth == 0)
        return layout;

    int color = -1, bold = 0;
    char* hint = hintsCallback(l->buf, &color, &bold);
    if (!hint)
        return layout;

    size_t hintlen = strlen(hint);
    size_t hintwidth = utf8StrWidth(hint, hintlen);

    if (multilineLayout && hintwidth > hintmaxwidth) {
        layout.wrapped = 1;
        hintmaxwidth = cols;
    }

    if (hintwidth > hintmaxwidth) {
        size_t i = 0, w = 0;
        while (i < hintlen) {
            size_t clen = utf8NextCharLen(hint, i, hintlen);
            int cwidth = utf8SingleCharWidth(hint + i, clen);
            if (w + cwidth > hintmaxwidth)
                break;
            w += cwidth;
            i += clen;
        }
        hintwidth = w;
    }

    layout.width = hintwidth;
    if (freeHintsCallback)
        freeHintsCallback(hint);
    return layout;
}

size_t linenoiseDisplayWidth(const char* text, size_t length) {
    return utf8StrWidth(text, length);
}

/* Helper of refreshSingleLine() and refreshMultiLine() to show hints
 * to the right of the prompt. Now uses display widths for proper UTF-8. */
/* Returns the number of extra rows added (0 or 1) so callers can adjust row
 * tracking for correct cursor repositioning. */
int refreshShowHints(struct abuf* ab, struct linenoiseState* l, int pwidth) {
    int extra_rows = 0;
    char seq[64];
    size_t bufwidth = utf8StrWidth(l->buf, l->len);
    size_t total = pwidth + bufwidth;
    int multilineLayout = mlmode;
    /* In multi-line mode the hint sits after the last character on the last
     * wrapped line.  In single-line mode only show when all content fits on
     * one line (original behaviour). */
    size_t last_used = total % l->cols;
    size_t hintmaxwidth = multilineLayout ? (last_used == 0 ? l->cols : l->cols - last_used) : (total < l->cols ? l->cols - total : 0);
    if (hintsCallback && hintmaxwidth > 0) {
        int color = -1, bold = 0;
        char* hint = hintsCallback(l->buf, &color, &bold);
        if (hint) {
            size_t hintlen = strlen(hint);
            size_t hintwidth = utf8StrWidth(hint, hintlen);
            /* In multi-line mode, wrap hint to next line when it doesn't fit. */
            if (multilineLayout && hintwidth > hintmaxwidth) {
                abAppend(ab, "\r\n", 2);
                extra_rows = 1;
                hintmaxwidth = l->cols;
            }
            /* Truncate hint to fit, respecting UTF-8 boundaries. */
            if (hintwidth > hintmaxwidth) {
                size_t i = 0, w = 0;
                while (i < hintlen) {
                    size_t clen = utf8NextCharLen(hint, i, hintlen);
                    int cwidth = utf8SingleCharWidth(hint + i, clen);
                    if (w + cwidth > hintmaxwidth)
                        break;
                    w += cwidth;
                    i += clen;
                }
                hintlen = i;
            }
            if (bold == 1 && color == -1)
                color = 37;
            if (color != -1 || bold != 0)
                snprintf(seq, 64, "\033[%d;%d;49m", bold, color);
            else
                seq[0] = '\0';
            abAppend(ab, seq, strlen(seq));
            abAppend(ab, hint, hintlen);
            if (color != -1 || bold != 0)
                abAppend(ab, "\033[0m", 4);
            /* Call the function to free the hint returned. */
            if (freeHintsCallback)
                freeHintsCallback(hint);
        }
    }
    return extra_rows;
}

/* Single line low level line refresh.
 *
 * Rewrite the currently edited line accordingly to the buffer content,
 * cursor position, and number of columns of the terminal.
 *
 * Flags is REFRESH_* macros. The function can just remove the old
 * prompt, just write it, or both.
 *
 * This function is UTF-8 aware and uses display widths (not byte counts)
 * for cursor positioning and horizontal scrolling. */
static void refreshSingleLine(struct linenoiseState* l, int flags) {
    char seq[64];
    size_t pwidth = utf8StrWidth(l->prompt, l->plen); /* Prompt display width */
    int fd = l->ofd;
    char* buf = l->buf;
    size_t len = l->len; /* Byte length of buffer to display */
    size_t pos = l->pos; /* Byte position of cursor */
    size_t poscol;       /* Display column of cursor */
    size_t lencol;       /* Display width of buffer */
    struct abuf ab;

    /* Calculate the display width up to cursor and total display width. */
    poscol = utf8StrWidth(buf, pos);
    lencol = utf8StrWidth(buf, len);

    /* Scroll the buffer horizontally if cursor is past the right edge.
     * We need to trim full UTF-8 characters from the left until the
     * cursor position fits within the terminal width. */
    while (pwidth + poscol >= l->cols) {
        size_t clen = utf8NextCharLen(buf, 0, len);
        int cwidth = utf8SingleCharWidth(buf, clen);
        buf += clen;
        len -= clen;
        pos -= clen;
        poscol -= cwidth;
        lencol -= cwidth;
    }

    /* Trim from the right if the line still doesn't fit. */
    while (pwidth + lencol > l->cols) {
        size_t clen = utf8PrevCharLen(buf, len);
        int cwidth = utf8SingleCharWidth(buf + len - clen, clen);
        len -= clen;
        lencol -= cwidth;
    }

    abInit(&ab);
    /* Cursor to left edge */
    snprintf(seq, sizeof(seq), "\r");
    abAppend(&ab, seq, strlen(seq));

    if (flags & REFRESH_WRITE) {
        /* Write the prompt and the current buffer content */
        abAppend(&ab, l->prompt, l->plen);
        if (maskmode == 1) {
            /* In mask mode, we output one '*' per UTF-8 character, not byte */
            size_t i = 0;
            while (i < len) {
                abAppend(&ab, "*", 1);
                i += utf8NextCharLen(buf, i, len);
            }
        } else {
            abAppend(&ab, buf, len);
        }
        /* Show hints if any. */
        refreshShowHints(&ab, l, pwidth);
    }

    /* Erase to right */
    snprintf(seq, sizeof(seq), "\x1b[0K");
    abAppend(&ab, seq, strlen(seq));

    if (flags & REFRESH_WRITE) {
        /* Move cursor to original position (using display column, not byte). */
        snprintf(seq, sizeof(seq), "\r\x1b[%dC", (int)(poscol + pwidth));
        abAppend(&ab, seq, strlen(seq));
    }

    if (outputCallback)
        outputCallback(ab.b, ab.len);
    else if (linenoiseWrite(fd, ab.b, ab.len) == -1) {
    } /* Can't recover from write error. */
    abFree(&ab);
}

/* Multi line low level line refresh.
 *
 * Rewrite the currently edited line accordingly to the buffer content,
 * cursor position, and number of columns of the terminal.
 *
 * Flags is REFRESH_* macros. The function can just remove the old
 * prompt, just write it, or both.
 *
 * This function is UTF-8 aware and uses display widths for positioning. */
static void refreshMultiLine(struct linenoiseState* l, int flags) {
    char seq[64];
    size_t pwidth = utf8StrWidth(l->prompt, l->plen); /* Prompt display width */
    int has_explicit_newline = memchr(l->buf, '\n', l->len) != NULL;
    size_t bufwidth = utf8StrWidth(l->buf, l->len);         /* Buffer display width */
    size_t poswidth = utf8StrWidth(l->buf, l->pos);         /* Cursor display width */
    int rows = (pwidth + bufwidth + l->cols - 1) / l->cols; /* rows used by current buf. */
    int rpos = l->oldrpos;                                  /* cursor relative row from previous refresh. */
    int rpos2;                                              /* rpos after refresh. */
    int col;                                                /* column position, zero-based. */
    int end_wrap_pending = 0;
    int old_rows = l->oldrows;
    int fd = l->ofd, j;
    struct abuf ab;

    if (has_explicit_newline) {
        struct visualPosition endpos = visualPositionForBuffer(l->buf, l->len, l->len, pwidth, l->cols);
        struct visualPosition curpos = visualPositionForBuffer(l->buf, l->len, l->pos, pwidth, l->cols);
        rows = endpos.row + 1;
        end_wrap_pending = endpos.wrap_pending;
        rpos2 = curpos.row + 1;
        col = curpos.col;
    }

    l->oldrows = rows;

    /* First step: clear all the lines used before. To do so start by
     * going to the last row. */
    abInit(&ab);

    if (flags & REFRESH_CLEAN) {
        if (old_rows - rpos > 0) {
            lndebug("go down %d", old_rows - rpos);
            snprintf(seq, 64, "\x1b[%dB", old_rows - rpos);
            abAppend(&ab, seq, strlen(seq));
        }

        /* Now for every row clear it, go up. */
        for (j = 0; j < old_rows - 1; j++) {
            lndebug("clear+up");
            snprintf(seq, 64, "\r\x1b[0K\x1b[1A");
            abAppend(&ab, seq, strlen(seq));
        }
    }

    if (flags & REFRESH_ALL) {
        /* Clean the top line. */
        lndebug("clear");
        snprintf(seq, 64, "\r\x1b[0K");
        abAppend(&ab, seq, strlen(seq));
    }

    if (flags & REFRESH_WRITE) {
        /* Write the prompt and the current buffer content */
        abAppend(&ab, l->prompt, l->plen);
        if (maskmode == 1) {
            /* In mask mode, output one '*' per UTF-8 character, not byte */
            size_t i = 0;
            while (i < l->len) {
                if (has_explicit_newline && l->buf[i] == '\n') {
                    abAppend(&ab, "\r\n", 2);
                    i++;
                } else {
                    abAppend(&ab, "*", 1);
                    i += utf8NextCharLen(l->buf, i, l->len);
                }
            }
        } else {
            abAppend(&ab, "\033[38;5;153m", 11);
            if (has_explicit_newline)
                abAppendEditableBuffer(&ab, l->buf, l->len);
            else
                abAppend(&ab, l->buf, l->len);
            abAppend(&ab, "\033[0m", 4);
        }

        if (has_explicit_newline && end_wrap_pending) {
            /* Materialize the final pending wrap before cursor movement. */
            abAppend(&ab, "\r\n", 2);
        }
        if (!has_explicit_newline) {
            /* Show hints if any.  Track extra rows for correct cursor repositioning. */
            rows += refreshShowHints(&ab, l, pwidth);
            if (rows > (int)l->oldrows)
                l->oldrows = rows;

            /* If we are at the very end of the screen with our prompt, we need to
             * emit a newline and move the prompt to the first column. */
            if (l->pos && l->pos == l->len && (poswidth + pwidth) % l->cols == 0) {
                lndebug("<newline>");
                abAppend(&ab, "\n", 1);
                snprintf(seq, 64, "\r");
                abAppend(&ab, seq, strlen(seq));
                rows++;
                if (rows > (int)l->oldrows)
                    l->oldrows = rows;
            }

            /* Move cursor to right position. */
            rpos2 = (pwidth + poswidth + l->cols) / l->cols; /* Current cursor relative row */
            col = (pwidth + poswidth) % l->cols;
        }
        lndebug("rpos2 %d", rpos2);

        /* Go up till we reach the expected position. */
        if (rows - rpos2 > 0) {
            lndebug("go-up %d", rows - rpos2);
            snprintf(seq, 64, "\x1b[%dA", rows - rpos2);
            abAppend(&ab, seq, strlen(seq));
        }

        /* Set column. */
        lndebug("set col %d", 1 + col);
        if (col)
            snprintf(seq, 64, "\r\x1b[%dC", col);
        else
            snprintf(seq, 64, "\r");
        abAppend(&ab, seq, strlen(seq));
    }

    lndebug("\n");
    l->oldpos = l->pos;
    if (flags & REFRESH_WRITE) {
        l->oldrpos = rpos2;
        l->rendered_cols = l->cols;
        l->rendered_len = l->len;
        l->rendered_pos = l->pos;
    }

    if (outputCallback)
        outputCallback(ab.b, ab.len);
    else if (linenoiseWrite(fd, ab.b, ab.len) == -1) {
    } /* Can't recover from write error. */
    abFree(&ab);
}

/* Calls the two low level functions refreshSingleLine() or
 * refreshMultiLine() according to the selected mode. */
static void refreshLineWithFlags(struct linenoiseState* l, int flags) {
    int cols = getColumns(l->ifd, l->ofd);
    if (cols > 0)
        l->cols = cols;
    if (mlmode && l->oldrows && l->rendered_cols && l->cols != l->rendered_cols) {
        /* The terminal has reflowed the visible draft. Clear its new rows,
         * rather than walking the geometry from the previous width. */
        const size_t len = l->rendered_len < l->len ? l->rendered_len : l->len;
        const size_t pos = l->rendered_pos < len ? l->rendered_pos : len;
        const size_t pwidth = utf8StrWidth(l->prompt, l->plen);
        const struct visualPosition end = visualPositionForBuffer(l->buf, len, len, pwidth, l->cols);
        const struct visualPosition cur = visualPositionForBuffer(l->buf, len, pos, pwidth, l->cols);
        l->oldrows = end.row + 1;
        l->oldrpos = cur.row + 1;
        l->rendered_cols = l->cols;
    }

    if (mlmode)
        refreshMultiLine(l, flags);
    else
        refreshSingleLine(l, flags);
}

/* Utility function to avoid specifying REFRESH_ALL all the times. */
static void refreshLine(struct linenoiseState* l) {
    size_t start, end;
    if (protectedSpan(l, l->pos, &start, &end) && l->pos > start && l->pos < end)
        l->pos = l->pos > l->rendered_pos ? end : start;
    refreshLineWithFlags(l, REFRESH_ALL);
}

int linenoiseTakeResize(void) {
    int pending = gotResize;
    gotResize = 0;
    return pending;
}

static int handlePendingResize(struct linenoiseState* l) {
    if (!gotResize)
        return 0;
    gotResize = 0;
    int cols = getColumns(l->ifd, l->ofd);
    if (cols > 0)
        l->cols = cols;
    return 0;
}

/* Hide the current line, when using the multiplexing API. */
void linenoiseHide(struct linenoiseState* l) {
    refreshLineWithFlags(l, REFRESH_CLEAN);
}

/* Show the current line, when using the multiplexing API. */
void linenoiseShow(struct linenoiseState* l) {
    if (l->in_completion) {
        refreshLineWithCompletion(l, NULL, REFRESH_WRITE);
    } else {
        refreshLineWithFlags(l, REFRESH_WRITE);
    }
}

/* Insert the character(s) 'c' of length 'clen' at cursor current position.
 * This handles both single-byte ASCII and multi-byte UTF-8 sequences.
 *
 * On error writing to the terminal -1 is returned, otherwise 0. */
int linenoiseEditInsert(struct linenoiseState* l, const char* c, size_t clen) {
    if (l->len + clen <= l->buflen) {
        if (l->len == l->pos) {
            /* Append at end of line. */
            memcpy(l->buf + l->pos, c, clen);
            l->pos += clen;
            l->len += clen;
            l->buf[l->len] = '\0';
            if ((!outputCallback && !mlmode && utf8StrWidth(l->prompt, l->plen) + utf8StrWidth(l->buf, l->len) < l->cols &&
                 !hintsCallback)) {
                /* Avoid a full update of the line in the trivial case:
                 * single-width char, no hints, fits in one line. */
                if (maskmode == 1) {
                    if (linenoiseWrite(l->ofd, "*", 1) == -1)
                        return -1;
                } else {
                    if (linenoiseWrite(l->ofd, c, clen) == -1)
                        return -1;
                }
            } else {
                refreshLine(l);
            }
        } else {
            /* Insert in the middle of the line. */
            memmove(l->buf + l->pos + clen, l->buf + l->pos, l->len - l->pos);
            memcpy(l->buf + l->pos, c, clen);
            l->len += clen;
            l->pos += clen;
            l->buf[l->len] = '\0';
            refreshLine(l);
        }
    }
    return 0;
}

/* Move cursor on the left. Moves by one UTF-8 character, not byte. */
void linenoiseEditMoveLeft(struct linenoiseState* l) {
    if (l->pos > 0) {
        size_t start, end;
        l->pos = protectedSpan(l, l->pos - 1, &start, &end) ? start : l->pos - utf8PrevCharLen(l->buf, l->pos);
        refreshLine(l);
    }
}

/* Move cursor on the right. Moves by one UTF-8 character, not byte. */
void linenoiseEditMoveRight(struct linenoiseState* l) {
    if (l->pos != l->len) {
        size_t start, end;
        l->pos = protectedSpan(l, l->pos, &start, &end) ? end : l->pos + utf8NextCharLen(l->buf, l->pos, l->len);
        refreshLine(l);
    }
}

/* Move cursor to the start of the line. */
void linenoiseEditMoveHome(struct linenoiseState* l) {
    if (l->pos != 0) {
        l->pos = 0;
        refreshLine(l);
    }
}

/* Move cursor to the end of the line. */
void linenoiseEditMoveEnd(struct linenoiseState* l) {
    if (l->pos != l->len) {
        l->pos = l->len;
        refreshLine(l);
    }
}

/* Substitute the currently edited line with the next or previous history
 * entry as specified by 'dir'. */
#define LINENOISE_HISTORY_NEXT 0
#define LINENOISE_HISTORY_PREV 1
void linenoiseEditHistoryNext(struct linenoiseState* l, int dir) {
    if (history_len > 1) {
        /* Update the current history entry before to
         * overwrite it with the next one. */
        free(history[history_len - 1 - l->history_index]);
        history[history_len - 1 - l->history_index] = strdup(l->buf);
        /* Show the new entry */
        l->history_index += (dir == LINENOISE_HISTORY_PREV) ? 1 : -1;
        if (l->history_index < 0) {
            l->history_index = 0;
            return;
        } else if (l->history_index >= history_len) {
            l->history_index = history_len - 1;
            return;
        }
        strncpy(l->buf, history[history_len - 1 - l->history_index], l->buflen);
        l->buf[l->buflen - 1] = '\0';
        l->len = l->pos = strlen(l->buf);
        refreshLine(l);
    }
}

static int linenoiseEditMoveVertical(struct linenoiseState* l, int dir) {
    if (memchr(l->buf, '\n', l->len) == NULL)
        return 0;

    size_t cur_start = lineStartAt(l->buf, l->pos);
    size_t cur_end = lineEndAt(l->buf, l->len, l->pos);
    size_t target_col = displayWidthBetween(l->buf, cur_start, l->pos);

    if (dir == LINENOISE_HISTORY_PREV) {
        if (cur_start == 0)
            return 0;
        size_t prev_end = cur_start - 1;
        size_t prev_start = lineStartAt(l->buf, prev_end);
        l->pos = positionForDisplayColumn(l->buf, prev_start, prev_end, target_col);
        refreshLine(l);
        return 1;
    }

    if (cur_end >= l->len)
        return 0;
    size_t next_start = cur_end + 1;
    size_t next_end = lineEndAt(l->buf, l->len, next_start);
    l->pos = positionForDisplayColumn(l->buf, next_start, next_end, target_col);
    refreshLine(l);
    return 1;
}

/* Delete the character at the right of the cursor without altering the cursor
 * position. Basically this is what happens with the "Delete" keyboard key.
 * Now handles multi-byte UTF-8 characters. */
void linenoiseEditDelete(struct linenoiseState* l) {
    if (l->len > 0 && l->pos < l->len) {
        size_t clen = utf8NextCharLen(l->buf, l->pos, l->len);
        size_t start, end;
        if (protectedSpan(l, l->pos, &start, &end)) {
            l->pos = start;
            clen = end - start;
        }
        memmove(l->buf + l->pos, l->buf + l->pos + clen, l->len - l->pos - clen);
        l->len -= clen;
        l->buf[l->len] = '\0';
        refreshLine(l);
    }
}

/* Backspace implementation. Deletes the UTF-8 character before the cursor. */
void linenoiseEditBackspace(struct linenoiseState* l) {
    if (l->pos > 0 && l->len > 0) {
        size_t clen = utf8PrevCharLen(l->buf, l->pos);
        size_t start, end;
        if (protectedSpan(l, l->pos - 1, &start, &end)) {
            l->pos = end;
            clen = end - start;
        }
        memmove(l->buf + l->pos - clen, l->buf + l->pos, l->len - l->pos);
        l->pos -= clen;
        l->len -= clen;
        l->buf[l->len] = '\0';
        refreshLine(l);
    }
}

/* Delete the previous word, maintaining the cursor at the start of the
 * current word. Handles UTF-8 by moving character-by-character. */
void linenoiseEditDeletePrevWord(struct linenoiseState* l) {
    size_t old_pos = l->pos;
    size_t diff;

    /* Skip spaces before the word (move backwards by UTF-8 chars). */
    while (l->pos > 0 && l->buf[l->pos - 1] == ' ')
        l->pos -= utf8PrevCharLen(l->buf, l->pos);
    /* Skip non-space characters (move backwards by UTF-8 chars). */
    while (l->pos > 0 && l->buf[l->pos - 1] != ' ')
        l->pos -= utf8PrevCharLen(l->buf, l->pos);
    size_t start, end;
    if (protectedSpan(l, l->pos, &start, &end) && l->pos > start)
        l->pos = start;
    diff = old_pos - l->pos;
    memmove(l->buf + l->pos, l->buf + old_pos, l->len - old_pos + 1);
    l->len -= diff;
    refreshLine(l);
}

/* Move cursor to the start of the previous word. */
static void linenoiseEditMoveWordPrev(struct linenoiseState* l) {
    while (l->pos > 0 && l->buf[l->pos - 1] == ' ')
        l->pos -= utf8PrevCharLen(l->buf, l->pos);
    while (l->pos > 0 && l->buf[l->pos - 1] != ' ')
        l->pos -= utf8PrevCharLen(l->buf, l->pos);
    refreshLine(l);
}

/* Move cursor to the start of the next word. */
static void linenoiseEditMoveWordNext(struct linenoiseState* l) {
    while (l->pos < l->len && l->buf[l->pos] == ' ')
        l->pos += utf8NextCharLen(l->buf, l->pos, l->len);
    while (l->pos < l->len && l->buf[l->pos] != ' ')
        l->pos += utf8NextCharLen(l->buf, l->pos, l->len);
    refreshLine(l);
}

/* This function is part of the multiplexed API of Linenoise, that is used
 * in order to implement the blocking variant of the API but can also be
 * called by the user directly in an event driven program. It will:
 *
 * 1. Initialize the linenoise state passed by the user.
 * 2. Put the terminal in RAW mode.
 * 3. Show the prompt.
 * 4. Return control to the user, that will have to call linenoiseEditFeed()
 *    each time there is some data arriving in the standard input.
 *
 * The user can also call linenoiseEditHide() and linenoiseEditShow() if it
 * is required to show some input arriving asyncronously, without mixing
 * it with the currently edited line.
 *
 * When linenoiseEditFeed() returns non-NULL, the user finished with the
 * line editing session (pressed enter CTRL-D/C): in this case the caller
 * needs to call linenoiseEditStop() to put back the terminal in normal
 * mode. This will not destroy the buffer, as long as the linenoiseState
 * is still valid in the context of the caller.
 *
 * The function returns 0 on success, or -1 if writing to standard output
 * fails. If stdin_fd or stdout_fd are set to -1, the default is to use
 * STDIN_FILENO and STDOUT_FILENO.
 */
int linenoiseEditStart(struct linenoiseState* l, int stdin_fd, int stdout_fd, char* buf, size_t buflen, const char* prompt) {
    /* Populate the linenoise state that we pass to functions implementing
     * specific editing functionalities. */
    l->pending_byte = -1;
    l->bracketed_paste = initial_paste;
    l->paste_start = 0;
    initial_paste = 0;
    l->in_completion = 0;
    l->ifd = stdin_fd != -1 ? stdin_fd : STDIN_FILENO;
    l->ofd = stdout_fd != -1 ? stdout_fd : STDOUT_FILENO;
    l->buf = buf;
    l->buflen = buflen;
    l->prompt = prompt;
    l->plen = strlen(prompt);
    l->oldpos = l->pos = 0;
    l->len = 0;

    /* Enter raw mode. */
    if (enableRawMode(l->ifd) == -1)
        return -1;

    l->cols = getColumns(stdin_fd, stdout_fd);
    l->oldrows = 0;
    l->rendered_cols = l->rendered_len = l->rendered_pos = 0;
    l->oldrpos = 1;
    l->history_index = 0;

    /* Buffer starts empty. */
    l->buf[0] = '\0';
    l->buflen--; /* Make sure there is always space for the nulterm */

    /* If stdin is not a tty, stop here with the initialization. We
     * will actually just read a line from standard input in blocking
     * mode later, in linenoiseEditFeed(). */
    if (!isatty(l->ifd) && !getenv("LINENOISE_ASSUME_TTY"))
        return 0;

    if (initial_text) {
        l->len = l->pos = strlen(initial_text);
        if (l->len > l->buflen)
            l->len = l->pos = l->buflen;
        memcpy(l->buf, initial_text, l->len);
        l->buf[l->len] = '\0';
        free(initial_text);
        initial_text = NULL;
    }
    if (linenoiseWrite(l->ofd, "\033[?2004h\033[>4;2m\033[>1u", 20) < 0)
        return -1;
    installWinchHandler();

    /* The latest history entry is always our current buffer, that
     * initially is just an empty string. */
    linenoiseHistoryAdd("");

    refreshLine(l);
    return 0;
}

char* linenoiseInterrupted = "linenoise: interrupted";
static volatile int interruptRequested = 0;
static char interruptedDraft[4096];
void linenoiseInterrupt(void) {
    interruptRequested = 1;
}
const char* linenoiseInterruptedDraft(void) {
    return interruptedDraft;
}
char* linenoiseEditMore = "If you see this, you are misusing the API: when linenoiseEditFeed() is called, if it returns "
                          "linenoiseEditMore the user is yet editing the line. See the README file for more information.";

/* This function is part of the multiplexed API of linenoise, see the top
 * comment on linenoiseEditStart() for more information. Call this function
 * each time there is some data to read from the standard input file
 * descriptor. In the case of blocking operations, this function can just be
 * called in a loop, and block.
 *
 * The function returns linenoiseEditMore to signal that line editing is still
 * in progress, that is, the user didn't yet pressed enter / CTRL-D. Otherwise
 * the function returns the pointer to the heap-allocated buffer with the
 * edited line, that the user should free with linenoiseFree().
 *
 * On special conditions, NULL is returned and errno is populated:
 *
 * EAGAIN if the user pressed Ctrl-C
 * ENOENT if the user pressed Ctrl-D
 *
 * Some other errno: I/O error.
 */
/* A lone Escape must not block the composer or terminal event pump. */
static int readEscapeByte(int fd, char* byte) {
    fd_set ready;
    struct timeval timeout = {0, 50000};
    FD_ZERO(&ready);
    FD_SET(fd, &ready);
    if (fd == STDIN_FILENO && queryInputLen)
        return linenoiseRead(fd, byte, 1) == 1;
    return select(fd + 1, &ready, NULL, NULL, &timeout) > 0 && linenoiseRead(fd, byte, 1) == 1;
}

char* linenoiseEditFeed(struct linenoiseState* l) {
    /* Not a TTY, pass control to line reading without character
     * count limits. */
    if (!isatty(l->ifd) && !getenv("LINENOISE_ASSUME_TTY"))
        return linenoiseNoTTY();

    char c;
    int nread;
    char seq[3];

    if (handlePendingResize(l) && l->pending_byte < 0)
        return linenoiseEditMore;

    /* When Ctrl+C is pending, use select() so we can auto-expire the hint after 3s. */
    if (ctrl_c_pending && l->pending_byte < 0) {
        time_t now = time(NULL);
        long elapsed = (long)(now - ctrl_c_time);
        if (elapsed >= 3) {
            ctrl_c_pending = 0;
            refreshLine(l);
        } else {
            struct timeval tv;
            tv.tv_sec = 3 - elapsed;
            tv.tv_usec = 0;
            fd_set fds;
            FD_ZERO(&fds);
            FD_SET(l->ifd, &fds);
            int sel = select(l->ifd + 1, &fds, NULL, NULL, &tv);
            if (sel == 0) {
                /* Timeout: 3s expired, clear hint and keep waiting for input. */
                ctrl_c_pending = 0;
                refreshLine(l);
                return linenoiseEditMore;
            }
            if (sel < 0 && errno == EINTR) {
                if (handlePendingResize(l))
                    return linenoiseEditMore;
                return linenoiseEditMore;
            }
            /* sel < 0 (EINTR etc.) or sel > 0: fall through to read. */
        }
    }

    if (l->pending_byte >= 0) {
        c = (char)l->pending_byte;
        l->pending_byte = -1;
        nread = 1;
    } else
        nread = linenoiseRead(l->ifd, &c, 1);
    if (nread < 0) {
        if (errno == EINTR) {
            if (handlePendingResize(l))
                return linenoiseEditMore;
            return linenoiseEditMore;
        }
        return (errno == EAGAIN || errno == EWOULDBLOCK) ? linenoiseEditMore : NULL;
    } else if (nread == 0) {
        return NULL;
    }

    if (l->bracketed_paste && c != ESC) {
        if (c == '\r')
            c = '\n';
        if ((c == '\n' || c == '\t' || (unsigned char)c >= 32) && l->len < l->buflen) {
            memmove(l->buf + l->pos + 1, l->buf + l->pos, l->len - l->pos);
            l->buf[l->pos++] = c;
            l->buf[++l->len] = '\0';
        }
        return linenoiseEditMore;
    }
    /* Only autocomplete when the callback is set. completeLine()
     * returns the character to be handled next, or zero when the
     * key was consumed to navigate completions. */
    /* Any key other than Ctrl+C clears the double-press hint. ESC is deferred
     * until after CSI-u decoding so \033[99;5u (Ctrl+C) preserves it. */
    const int saved_ctrl_c_pending = ctrl_c_pending;
    if (c != CTRL_C)
        ctrl_c_pending = 0;

    if ((l->in_completion || c == 9 /* TAB */) && completionCallback != NULL) {
        int retval = completeLine(l, c);
        /* Read next character when 0 */
        if (retval == 0)
            return linenoiseEditMore;
        c = retval;
    }

    switch (c) {
    case '\n':
    case ENTER: /* enter */
        history_len--;
        free(history[history_len]);
        if (mlmode)
            linenoiseEditMoveEnd(l);
        submitting = 1;
        if (hintsCallback) {
            linenoiseHintsCallback* hc = hintsCallback;
            hintsCallback = NULL;
            refreshLine(l);
            hintsCallback = hc;
        } else {
            refreshLine(l);
        }
        submitting = 0;
        return submitCallback ? submitCallback(l->buf) : strdup(l->buf);
    case 22: /* Ctrl+V: hosts may insert non-text clipboard content. */
        if (pasteCallback) {
            char* pasted = pasteCallback(l->buf, l->buflen - l->len);
            if (pasted) {
                linenoiseEditInsert(l, pasted, strlen(pasted));
                free(pasted);
            }
        }
        break;
    case 7: /* Ctrl+G edits the current draft with VISUAL/EDITOR. */
        if (editorCallback) {
            linenoiseHide(l);
            disableRawMode(l->ifd);
            restoreWinchHandler();
            char* edited = editorCallback(l->buf);
            enableRawMode(l->ifd);
            installWinchHandler();
            if (edited) {
                l->len = l->pos = strlen(edited);
                if (l->len > l->buflen)
                    l->len = l->pos = l->buflen;
                memcpy(l->buf, edited, l->len);
                l->buf[l->len] = '\0';
                free(edited);
            }
            l->oldrows = 0;
            l->oldrpos = 1;
            refreshLine(l);
        }
        break;
    case CTRL_C: /* ctrl-c: first press shows hint, second press within 3s exits */
    {
        time_t now = time(NULL);
        if (ctrl_c_pending && (now - ctrl_c_time) < 3) {
            ctrl_c_pending = 0;
            errno = EAGAIN;
            return NULL;
        }
        ctrl_c_pending = 1;
        ctrl_c_time = now;
        refreshLine(l);
        break;
    }
    case BACKSPACE: /* backspace */
    case 8:         /* ctrl-h */
        linenoiseEditBackspace(l);
        break;
    case CTRL_D: /* ctrl-d, remove char at right of cursor, or if the
                    line is empty, act as end-of-file. */
        if (l->len > 0) {
            linenoiseEditDelete(l);
        } else {
            history_len--;
            free(history[history_len]);
            errno = ENOENT;
            return NULL;
        }
        break;
    case CTRL_T: /* ctrl-t, swaps current character with previous. */
    {
        size_t start, end;
        if ((l->pos > 0 && protectedSpan(l, l->pos - 1, &start, &end)) || protectedSpan(l, l->pos, &start, &end))
            break;
    }
        /* Handle UTF-8: swap the two UTF-8 characters around cursor. */
        if (l->pos > 0 && l->pos < l->len) {
            char tmp[32];
            size_t prevlen = utf8PrevCharLen(l->buf, l->pos);
            size_t currlen = utf8NextCharLen(l->buf, l->pos, l->len);
            size_t prevstart = l->pos - prevlen;
            /* Copy current char to tmp, move previous char right, paste tmp. */
            memcpy(tmp, l->buf + l->pos, currlen);
            memmove(l->buf + prevstart + currlen, l->buf + prevstart, prevlen);
            memcpy(l->buf + prevstart, tmp, currlen);
            if (l->pos + currlen <= l->len)
                l->pos += currlen;
            refreshLine(l);
        }
        break;
    case CTRL_B: /* ctrl-b */
        linenoiseEditMoveLeft(l);
        break;
    case CTRL_F: /* ctrl-f */
        linenoiseEditMoveRight(l);
        break;
    case CTRL_P: /* ctrl-p */
        linenoiseEditHistoryNext(l, LINENOISE_HISTORY_PREV);
        break;
    case CTRL_N: /* ctrl-n */
        linenoiseEditHistoryNext(l, LINENOISE_HISTORY_NEXT);
        break;
    case ESC: /* escape sequence */
        /* Read the next two bytes representing the escape sequence.
         * Use two calls to handle slow terminals returning the two
         * chars at different times. */
        if (!readEscapeByte(l->ifd, seq))
            break;
        if (seq[0] == 'v' && pasteCallback) {
            char* pasted = pasteCallback(l->buf, l->buflen - l->len);
            if (pasted) {
                linenoiseEditInsert(l, pasted, strlen(pasted));
                free(pasted);
            }
            break;
        }
        if (seq[0] == ENTER || seq[0] == '\n') {
            char nl = '\n';
            if (linenoiseEditInsert(l, &nl, 1))
                return NULL;
            break;
        }
        if (!readEscapeByte(l->ifd, seq + 1))
            break;

        /* ESC [ sequences. */
        if (seq[0] == '[') {
            if (seq[1] == '<') {
                /* SGR mouse reports: consume the complete report, including
                 * clicks we do not use, so coordinates never enter the draft. */
                char report[64], byte;
                size_t used = 0;
                int complete = 0;
                while (readEscapeByte(l->ifd, &byte)) {
                    if (byte == 'M' || byte == 'm') {
                        complete = byte == 'M';
                        break;
                    }
                    if (used + 1 < sizeof(report))
                        report[used++] = byte;
                }
                report[used] = '\0';
                unsigned int button, x, y;
                if (sscanf(report, "%u;%u;%u", &button, &x, &y) == 3) {
                    if (complete && wheelCallback && (button & 64) && !(button & 128) && (button & 3) < 2)
                        wheelCallback((button & 1) ? 1 : -1);
                    else if (mouseCallback)
                        mouseCallback((int)button, (int)x, (int)y, complete);
                }
            } else if (seq[1] == 'M') {
                /* Legacy X10 mouse encoding, used by older terminals. */
                char report[3];
                if (readEscapeByte(l->ifd, report) && readEscapeByte(l->ifd, report + 1) && readEscapeByte(l->ifd, report + 2)) {
                    const unsigned int button = (unsigned char)report[0] - 32;
                    if (wheelCallback && (button & 64) && !(button & 128) && (button & 3) < 2)
                        wheelCallback((button & 1) ? 1 : -1);
                }
            } else if (seq[1] >= '0' && seq[1] <= '9') {
                /* Read the full CSI parameter sequence up to its final byte ('@'..'~'). */
                char sequence[48] = {seq[1], 0}, extra;
                size_t used = 1;
                while (readEscapeByte(l->ifd, &extra)) {
                    if (used + 1 < sizeof(sequence))
                        sequence[used++] = extra;
                    if (extra >= '@' && extra <= '~')
                        break;
                }
                sequence[used] = '\0';
                const char final_byte = used > 0 ? sequence[used - 1] : 0;
                if (final_byte == 'u') {
                    /* Kitty keyboard protocol (CSI code[;modifier[:event]]u). */
                    unsigned int code = 0, modifier = 1, event = 1;
                    int consumed = 0, parsed = 0;
                    if (sscanf(sequence, "%uu%n", &code, &consumed) == 1 && consumed == (int)used) {
                        parsed = 1;
                    } else if (sscanf(sequence, "%u;%uu%n", &code, &modifier, &consumed) == 2 && consumed == (int)used) {
                        parsed = 1;
                    } else if (sscanf(sequence, "%u;%u:%uu%n", &code, &modifier, &event, &consumed) == 3 && consumed == (int)used) {
                        parsed = 1;
                    }
                    if (parsed && (event == 1 || event == 2)) {
                        if (code == 13) {
                            if (modifier == 1)
                                return linenoiseEditFeedChar(l, ENTER);
                            if (modifier == 2 || modifier == 3 || modifier == 4) {
                                char nl = '\n';
                                if (linenoiseEditInsert(l, &nl, 1))
                                    return NULL;
                            }
                        } else if (code == 9 && modifier == 1) {
                            return linenoiseEditFeedChar(l, TAB);
                        } else if (code == 127) {
                            if (modifier == 1)
                                linenoiseEditBackspace(l);
                            else if (modifier == 3 || modifier == 5)
                                linenoiseEditDeletePrevWord(l);
                        } else if (code == 27 && modifier == 1) {
                            if (saved_ctrl_c_pending) {
                                ctrl_c_pending = 0;
                                refreshLine(l);
                            }
                        } else if ((code == 86 || code == 118) && (modifier == 5 || modifier == 6) && pasteCallback) {
                            char* pasted = pasteCallback(l->buf, l->buflen - l->len);
                            if (pasted) {
                                linenoiseEditInsert(l, pasted, strlen(pasted));
                                free(pasted);
                            }
                        } else if (modifier == 5 && ((code >= 'a' && code <= 'z') || (code >= 'A' && code <= 'Z'))) {
                            const char ctrl_byte = (char)(code & 0x1f);
                            if (ctrl_byte == CTRL_C)
                                ctrl_c_pending = saved_ctrl_c_pending;
                            return linenoiseEditFeedChar(l, ctrl_byte);
                        } else if (modifier == 3 && (code == 'b' || code == 'B')) {
                            linenoiseEditMoveWordPrev(l);
                        } else if (modifier == 3 && (code == 'f' || code == 'F')) {
                            linenoiseEditMoveWordNext(l);
                        }
                    }
                } else if (final_byte == '~') {
                    unsigned int code = 0, modifier = 0, key = 0;
                    int consumed = 0;
                    if (strcmp(sequence, "200~") == 0) {
                        l->bracketed_paste = 1;
                        l->paste_start = l->pos;
                    } else if (strcmp(sequence, "201~") == 0) {
                        l->bracketed_paste = 0;
                        if (textPasteCallback && l->pos > l->paste_start && l->pos <= l->len) {
                            size_t r_start = l->paste_start;
                            size_t r_end = l->pos;
                            char* replacement = textPasteCallback(l->buf, l->paste_start, l->pos, &r_start, &r_end);
                            if (replacement) {
                                const size_t rep_len = strlen(replacement);
                                if (r_start <= r_end && r_end <= l->len && l->len - (r_end - r_start) + rep_len < l->buflen) {
                                    memmove(l->buf + r_start + rep_len, l->buf + r_end, l->len - r_end + 1);
                                    memcpy(l->buf + r_start, replacement, rep_len);
                                    l->len = l->len - (r_end - r_start) + rep_len;
                                    l->pos = r_start + rep_len;
                                }
                                free(replacement);
                            }
                        }
                        refreshLine(l);
                    } else if (strcmp(sequence, "5~") == 0) {
                        if (pageCallback)
                            pageCallback(-1);
                    } else if (strcmp(sequence, "6~") == 0) {
                        if (pageCallback)
                            pageCallback(1);
                    } else if (strcmp(sequence, "3~") == 0) {
                        linenoiseEditDelete(l);
                    } else if (sscanf(sequence, "%u;%u;%u~%n", &code, &modifier, &key, &consumed) == 3 && consumed == (int)used) {
                        if (code == 27 && key == 13 && (modifier == 2 || modifier == 3 || modifier == 4)) {
                            char nl = '\n';
                            if (linenoiseEditInsert(l, &nl, 1))
                                return NULL;
                        } else if (code == 27 && (key == 86 || key == 118) && (modifier == 5 || modifier == 6) && pasteCallback) {
                            char* pasted = pasteCallback(l->buf, l->buflen - l->len);
                            if (pasted) {
                                linenoiseEditInsert(l, pasted, strlen(pasted));
                                free(pasted);
                            }
                        }
                    }
                } else if (used == 4 && sequence[0] == '1' && sequence[1] == ';' && (sequence[2] == '5' || sequence[2] == '3')) {
                    /* Ctrl+Arrow / Alt+Arrow: \033[1;5A/B/C/D */
                    if (final_byte == 'D')
                        linenoiseEditMoveWordPrev(l);
                    else if (final_byte == 'C')
                        linenoiseEditMoveWordNext(l);
                } else {
                    /* Late cursor reports must never become draft text. */
                    char extra = seq[2];
                    while (!(extra >= '@' && extra <= '~') && readEscapeByte(l->ifd, &extra)) {
                    }
                }
            } else {
                switch (seq[1]) {
                case 'A': /* Up */
                    if (!linenoiseEditMoveVertical(l, LINENOISE_HISTORY_PREV))
                        linenoiseEditHistoryNext(l, LINENOISE_HISTORY_PREV);
                    break;
                case 'B': /* Down */
                    if (!linenoiseEditMoveVertical(l, LINENOISE_HISTORY_NEXT))
                        linenoiseEditHistoryNext(l, LINENOISE_HISTORY_NEXT);
                    break;
                case 'C': /* Right */
                    linenoiseEditMoveRight(l);
                    break;
                case 'D': /* Left */
                    linenoiseEditMoveLeft(l);
                    break;
                case 'H': /* Home */
                    linenoiseEditMoveHome(l);
                    break;
                case 'F': /* End*/
                    linenoiseEditMoveEnd(l);
                    break;
                }
            }
        }

        /* ESC O sequences. */
        else if (seq[0] == 'O') {
            switch (seq[1]) {
            case 'H': /* Home */
                linenoiseEditMoveHome(l);
                break;
            case 'F': /* End*/
                linenoiseEditMoveEnd(l);
                break;
            }
        }
        break;
    default:
        /* Handle UTF-8 multi-byte sequences. When we receive the first byte
         * of a multi-byte UTF-8 character, read the remaining bytes to
         * complete the sequence before inserting. */
        {
            char utf8[4];
            int utf8len = utf8ByteLen(c);
            utf8[0] = c;
            if (utf8len > 1) {
                /* Read remaining bytes of the UTF-8 sequence. */
                int i;
                for (i = 1; i < utf8len; i++) {
                    if (linenoiseRead(l->ifd, utf8 + i, 1) != 1)
                        break;
                }
            }
            if (linenoiseEditInsert(l, utf8, utf8len))
                return NULL;
        }
        break;
    case CTRL_U: /* Ctrl+u, delete to start of current line (or preceding newline if at line start). */
    {
        if (l->pos == 0)
            break;
        size_t line_start = l->pos;
        while (line_start > 0 && l->buf[line_start - 1] != '\n')
            line_start--;
        if (line_start == l->pos)
            line_start--;
        const size_t removed = l->pos - line_start;
        memmove(l->buf + line_start, l->buf + l->pos, l->len - l->pos + 1);
        l->len -= removed;
        l->pos = line_start;
        refreshLine(l);
        break;
    }
    case CTRL_K: /* Ctrl+k, delete from current to end of line. */
        l->buf[l->pos] = '\0';
        l->len = l->pos;
        refreshLine(l);
        break;
    case CTRL_A: /* Ctrl+a, go to the start of the line */
        linenoiseEditMoveHome(l);
        break;
    case CTRL_E: /* ctrl+e, go to the end of the line */
        linenoiseEditMoveEnd(l);
        break;
    case CTRL_L: /* ctrl+l, clear screen */
        linenoiseClearScreen();
        refreshLine(l);
        break;
    case CTRL_W: /* ctrl+w, delete previous word */
        linenoiseEditDeletePrevWord(l);
        break;
    }
    return linenoiseEditMore;
}

void linenoiseSetContinuousMode(int active) {
    continuous_mode = active;
    if (!active) {
        if (linenoiseWrite(STDOUT_FILENO, "\033[<u\033[>4;0m\033[?2004l", 19) < 0) {
        }
        disableRawMode(STDIN_FILENO);
    }
}

/* This is part of the multiplexed linenoise API. See linenoiseEditStart()
 * for more information. This function is called when linenoiseEditFeed()
 * returns something different than NULL. At this point the user input
 * is in the buffer, and we can restore the terminal in normal mode. */
char* linenoiseEditFeedChar(struct linenoiseState* l, char byte) {
    l->pending_byte = (unsigned char)byte;
    return linenoiseEditFeed(l);
}

void linenoiseEditStop(struct linenoiseState* l) {
    if (!isatty(l->ifd) && !getenv("LINENOISE_ASSUME_TTY"))
        return;
    if (!continuous_mode) {
        if (linenoiseWrite(l->ofd, "\033[<u\033[>4;0m\033[?2004l", 19) < 0) {
        }
        disableRawMode(l->ifd);
    }
    restoreWinchHandler();
    // printf("\n");
}

/* This just implements a blocking loop for the multiplexed API.
 * In many applications that are not event-drivern, we can just call
 * the blocking linenoise API, wait for the user to complete the editing
 * and return the buffer. */
static char* linenoiseBlockingEdit(int stdin_fd, int stdout_fd, char* buf, size_t buflen, const char* prompt) {
    struct linenoiseState l;

    /* Editing without a buffer is invalid. */
    if (buflen == 0) {
        errno = EINVAL;
        return NULL;
    }

    linenoiseEditStart(&l, stdin_fd, stdout_fd, buf, buflen, prompt);
    char* res;
    while (1) {
        if (idleCallback) {
            idleCallback(&l);
            if (interruptRequested) {
                /* Keep the unfinished line for the next prompt. */
                interruptRequested = 0;
                size_t length = l.len < sizeof(interruptedDraft) - 1 ? l.len : sizeof(interruptedDraft) - 1;
                memcpy(interruptedDraft, l.buf, length);
                interruptedDraft[length] = '\0';
                linenoiseHide(&l);
                res = linenoiseInterrupted;
                break;
            }
            if (gotResize) {
                handlePendingResize(&l);
                refreshLine(&l);
            }
            if (!linenoisePendingInput()) {
                fd_set ready;
                FD_ZERO(&ready);
                FD_SET(l.ifd, &ready);
                struct timeval timeout = {0, 100000};
                int available = select(l.ifd + 1, &ready, NULL, NULL, &timeout);
                if (available == 0 || (available < 0 && errno == EINTR))
                    continue;
                if (available < 0) {
                    res = NULL;
                    break;
                }
            }
        }
        res = linenoiseEditFeed(&l);
        if (res != linenoiseEditMore)
            break;
    }
    linenoiseEditStop(&l);
    return res;
}

/* This special mode is used by linenoise in order to print scan codes
 * on screen for debugging / development purposes. It is implemented
 * by the linenoise_example program using the --keycodes option. */
void linenoisePrintKeyCodes(void) {
    char quit[4];

    printf("Linenoise key codes debugging mode.\n"
           "Press keys to see scan codes. Type 'quit' at any time to exit.\n");
    if (enableRawMode(STDIN_FILENO) == -1)
        return;
    memset(quit, ' ', 4);
    while (1) {
        char c;
        int nread;

        nread = linenoiseRead(STDIN_FILENO, &c, 1);
        if (nread <= 0)
            continue;
        memmove(quit, quit + 1, sizeof(quit) - 1); /* shift string to left. */
        quit[sizeof(quit) - 1] = c;                /* Insert current char on the right. */
        if (memcmp(quit, "quit", sizeof(quit)) == 0)
            break;

        printf("'%c' %02x (%d) (type quit to exit)\n", isprint(c) ? c : '?', (int)c, (int)c);
        printf("\r"); /* Go left edge manually, we are in raw mode. */
        fflush(stdout);
    }
    disableRawMode(STDIN_FILENO);
}

/* This function is called when linenoise() is called with the standard
 * input file descriptor not attached to a TTY. So for example when the
 * program using linenoise is called in pipe or with a file redirected
 * to its standard input. In this case, we want to be able to return the
 * line regardless of its length (by default we are limited to 4k). */
static char* linenoiseNoTTY(void) {
    char* line = NULL;
    size_t len = 0, maxlen = 0;

    while (1) {
        if (len == maxlen) {
            if (maxlen == 0)
                maxlen = 16;
            maxlen *= 2;
            char* oldval = line;
            line = realloc(line, maxlen);
            if (line == NULL) {
                if (oldval)
                    free(oldval);
                return NULL;
            }
        }
        int c = fgetc(stdin);
        if (c == EOF || c == '\n') {
            if (c == EOF && len == 0) {
                free(line);
                return NULL;
            } else {
                line[len] = '\0';
                return line;
            }
        } else {
            line[len] = c;
            len++;
        }
    }
}

/* The high level function that is the main API of the linenoise library.
 * This function checks if the terminal has basic capabilities, just checking
 * for a blacklist of stupid terminals, and later either calls the line
 * editing function or uses dummy fgets() so that you will be able to type
 * something even in the most desperate of the conditions. */
char* linenoise(const char* prompt) {
    char buf[LINENOISE_MAX_LINE];

    if (!isatty(STDIN_FILENO) && !getenv("LINENOISE_ASSUME_TTY")) {
        /* Not a tty: read from file / pipe. In this mode we don't want any
         * limit to the line size, so we call a function to handle that. */
        return linenoiseNoTTY();
    } else if (isUnsupportedTerm()) {
        if (maskmode)
            return NULL; /* Never fall back to echoed input for a secret. */
        size_t len;

        printf("%s", prompt);
        fflush(stdout);
        if (fgets(buf, LINENOISE_MAX_LINE, stdin) == NULL)
            return NULL;
        len = strlen(buf);
        while (len && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) {
            len--;
            buf[len] = '\0';
        }
        return strdup(buf);
    } else {
        char* retval = linenoiseBlockingEdit(STDIN_FILENO, STDOUT_FILENO, buf, LINENOISE_MAX_LINE, prompt);
        return retval;
    }
}

/* This is just a wrapper the user may want to call in order to make sure
 * the linenoise returned buffer is freed with the same allocator it was
 * created with. Useful when the main program is using an alternative
 * allocator. */
void linenoiseFree(void* ptr) {
    if (ptr == linenoiseEditMore)
        return; // Protect from API misuse.
    free(ptr);
}

/* ================================ History ================================= */

void linenoiseHistoryClear(void) {
    if (history) {
        int j;

        for (j = 0; j < history_len; j++)
            free(history[j]);
        free(history);
        history = NULL;
        history_len = 0;
    }
}

/* At exit we'll try to fix the terminal to the initial conditions. */
static void linenoiseAtExit(void) {
    disableRawMode(STDIN_FILENO);
    linenoiseHistoryClear();
}

/* This is the API call to add a new entry in the linenoise history.
 * It uses a fixed array of char pointers that are shifted (memmoved)
 * when the history max length is reached in order to remove the older
 * entry and make room for the new one, so it is not exactly suitable for huge
 * histories, but will work well for a few hundred of entries.
 *
 * Using a circular buffer is smarter, but a bit more complex to handle. */
int linenoiseHistoryAdd(const char* line) {
    char* linecopy;

    if (history_max_len == 0)
        return 0;

    /* Initialization on first call. */
    if (history == NULL) {
        history = malloc(sizeof(char*) * history_max_len);
        if (history == NULL)
            return 0;
        memset(history, 0, (sizeof(char*) * history_max_len));
    }

    /* Don't add duplicated lines. */
    if (history_len && !strcmp(history[history_len - 1], line))
        return 0;

    /* Add an heap allocated copy of the line in the history.
     * If we reached the max length, remove the older line. */
    linecopy = strdup(line);
    if (!linecopy)
        return 0;
    if (history_len == history_max_len) {
        free(history[0]);
        memmove(history, history + 1, sizeof(char*) * (history_max_len - 1));
        history_len--;
    }
    history[history_len] = linecopy;
    history_len++;
    return 1;
}

/* Set the maximum length for the history. This function can be called even
 * if there is already some history, the function will make sure to retain
 * just the latest 'len' elements if the new history length value is smaller
 * than the amount of items already inside the history. */
int linenoiseHistorySetMaxLen(int len) {
    char** new;

    if (len < 1)
        return 0;
    if (history) {
        int tocopy = history_len;

        new = malloc(sizeof(char*) * len);
        if (new == NULL)
            return 0;

        /* If we can't copy everything, free the elements we'll not use. */
        if (len < tocopy) {
            int j;

            for (j = 0; j < tocopy - len; j++)
                free(history[j]);
            tocopy = len;
        }
        memset(new, 0, sizeof(char*) * len);
        memcpy(new, history + (history_len - tocopy), sizeof(char*) * tocopy);
        free(history);
        history = new;
    }
    history_max_len = len;
    if (history_len > history_max_len)
        history_len = history_max_len;
    return 1;
}

/* Save the history in the specified file. On success 0 is returned
 * otherwise -1 is returned. */
static void linenoiseHistorySaveEntry(FILE* fp, const char* line) {
    fputc('\x1f', fp);
    for (const char* p = line; *p; ++p) {
        if (*p == '\\')
            fputs("\\\\", fp);
        else if (*p == '\n')
            fputs("\\n", fp);
        else if (*p == '\r')
            fputs("\\r", fp);
        else
            fputc(*p, fp);
    }
    fputc('\n', fp);
}

static char* linenoiseHistoryDecodeEntry(const char* line) {
    if ((unsigned char)line[0] != 0x1f)
        return strdup(line);

    size_t len = strlen(line + 1);
    char* out = malloc(len + 1);
    if (!out)
        return NULL;

    size_t j = 0;
    for (size_t i = 1; line[i]; ++i) {
        if (line[i] == '\\' && line[i + 1]) {
            ++i;
            if (line[i] == 'n')
                out[j++] = '\n';
            else if (line[i] == 'r')
                out[j++] = '\r';
            else
                out[j++] = line[i];
        } else {
            out[j++] = line[i];
        }
    }
    out[j] = '\0';
    return out;
}

int linenoiseHistorySave(const char* filename) {
    mode_t old_umask = umask(S_IXUSR | S_IRWXG | S_IRWXO);
    FILE* fp;
    int j;

    fp = fopen(filename, "w");
    umask(old_umask);
    if (fp == NULL)
        return -1;
    fchmod(fileno(fp), S_IRUSR | S_IWUSR);
    for (j = 0; j < history_len; j++)
        linenoiseHistorySaveEntry(fp, history[j]);
    fclose(fp);
    return 0;
}

/* Load the history from the specified file. If the file does not exist
 * zero is returned and no operation is performed.
 *
 * If the file exists and the operation succeeded 0 is returned, otherwise
 * on error -1 is returned. */
int linenoiseHistoryLoad(const char* filename) {
    FILE* fp = fopen(filename, "r");
    char buf[LINENOISE_MAX_LINE];

    if (fp == NULL)
        return -1;

    while (fgets(buf, LINENOISE_MAX_LINE, fp) != NULL) {
        char* p;
        char* decoded;

        p = strchr(buf, '\r');
        if (!p)
            p = strchr(buf, '\n');
        if (p)
            *p = '\0';
        decoded = linenoiseHistoryDecodeEntry(buf);
        if (decoded) {
            linenoiseHistoryAdd(decoded);
            free(decoded);
        }
    }
    fclose(fp);
    return 0;
}
