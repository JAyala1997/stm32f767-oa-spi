/**
 * @file    cli.c
 * @brief   Line editor, tokenizer and dispatcher for the console CLI.
 *
 * Runs entirely in the CLI task: cli_run() blocks on the console, feeds each
 * character to the line editor and runs the command in place when a line is
 * complete. When the console is quiet the application's idle hook prints
 * asynchronous output (received frames, events); the prompt and the
 * half-typed line are then redrawn.
 */
#include "cli.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "console.h"

/* A full 1514-byte frame typed as "raw" hex with separators is ~4.5 KB. */
#define CLI_LINE_MAX 4600U
#define CLI_PROMPT   "oa> "

static const cli_cmd_t *s_cmds;
static size_t s_ncmds;

static char s_line[CLI_LINE_MAX];
static char s_prev[CLI_LINE_MAX];
static size_t s_len;
static int s_esc;          /* 0 none, 1 got ESC, 2 inside ESC [ or ESC O */
static int s_last_cr;      /* swallow the LF of a CR LF pair */

static void put(const char *s)
{
    console_write(s, (uint32_t)strlen(s));
}

static void prompt(void)
{
    put(CLI_PROMPT);
}

void cli_init(const cli_cmd_t *cmds, size_t count)
{
    s_cmds = cmds;
    s_ncmds = count;
    s_len = 0U;
    s_prev[0] = '\0';
}

void cli_print_help(void)
{
    for (size_t i = 0U; i < s_ncmds; i++) {
        printf("  %-8s %-34s %s\n", s_cmds[i].name, s_cmds[i].usage, s_cmds[i].help);
    }
}

/* Split in place. A quoted token keeps its opening quote as argv[i][0]. */
static int tokenize(char *line, char **argv, int max)
{
    int argc = 0;
    char *p = line;

    for (;;) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        if (argc >= max) {
            return -E2BIG;
        }
        if (*p == '"') {
            argv[argc++] = p;           /* token starts at the quote */
            char *w = p + 1;            /* write position (escapes shrink it) */
            char *r = p + 1;            /* read position */
            while (*r != '\0' && *r != '"') {
                if (*r == '\\' && r[1] != '\0') {
                    r++;
                    switch (*r) {
                    case 'n': *w++ = '\n'; break;
                    case 'r': *w++ = '\r'; break;
                    case 't': *w++ = '\t'; break;
                    default:  *w++ = *r;   break;   /* \\ and \" */
                    }
                    r++;
                } else {
                    *w++ = *r++;
                }
            }
            if (*r != '"') {
                return -EINVAL;         /* unterminated quote */
            }
            *w = '\0';
            p = r + 1;
            if (*p != '\0' && *p != ' ' && *p != '\t') {
                return -EINVAL;         /* text glued to the closing quote */
            }
        } else {
            argv[argc++] = p;
            while (*p != '\0' && *p != ' ' && *p != '\t') {
                p++;
            }
            if (*p != '\0') {
                *p++ = '\0';
            }
        }
    }
    return argc;
}

static void run_line(void)
{
    char *argv[CLI_MAX_ARGS];

    s_line[s_len] = '\0';
    if (s_len > 0U) {
        memcpy(s_prev, s_line, s_len + 1U);
    }
    const int argc = tokenize(s_line, argv, CLI_MAX_ARGS);
    s_len = 0U;

    if (argc == -E2BIG) {
        printf("error: more than %d arguments\n", CLI_MAX_ARGS);
        return;
    }
    if (argc < 0) {
        printf("error: unterminated or misplaced quote\n");
        return;
    }
    if (argc == 0 || argv[0][0] == '#') {
        return;                         /* empty line or comment (for pasted scripts) */
    }
    for (size_t i = 0U; i < s_ncmds; i++) {
        if (strcmp(argv[0], s_cmds[i].name) == 0) {
            const int ret = s_cmds[i].fn(argc, argv);
            if (ret == -EINVAL) {
                printf("usage: %s %s\n", s_cmds[i].name, s_cmds[i].usage);
            } else if (ret < 0) {
                printf("error: %s failed (%d)\n", s_cmds[i].name, ret);
            }
            return;
        }
    }
    printf("unknown command '%s' (try 'help')\n", argv[0]);
}

static void erase_line(void)
{
    while (s_len > 0U) {
        put("\b \b");
        s_len--;
    }
}

/* Feed one received character to the line editor. */
static void feed(int c)
{
    /* Keys arrive as ESC [ <params> <final> or ESC O <final> (e.g. Up =
     * ESC [ A, Delete = ESC [ 3 ~). Only Up is used (recall); the rest is
     * swallowed whole so no stray characters reach the line. */
    if (s_esc == 1) {
        s_esc = (c == '[' || c == 'O') ? 2 : 0;
        return;
    }
    if (s_esc == 2) {
        if (c >= 0x20 && c <= 0x3F) {
            return;                     /* parameter / intermediate byte */
        }
        s_esc = 0;
        if (c == 'A' && s_prev[0] != '\0') {
            erase_line();
            s_len = strlen(s_prev);
            memcpy(s_line, s_prev, s_len);
            console_write(s_line, (uint32_t)s_len);
        }
        return;
    }

    if (c == '\n' && s_last_cr) {
        s_last_cr = 0;
        return;
    }
    s_last_cr = (c == '\r');

    switch (c) {
    case '\r':
    case '\n':
        put("\n");
        run_line();
        prompt();
        break;
    case 0x1B:
        s_esc = 1;
        break;
    case 0x03:                          /* Ctrl-C */
        put("^C\n");
        s_len = 0U;
        prompt();
        break;
    case 0x08:
    case 0x7F:
        if (s_len > 0U) {
            s_len--;
            put("\b \b");
        }
        break;
    default:
        if (c == '\t') {
            c = ' ';                    /* tabs separate arguments like spaces */
        }
        if (c >= 0x20 && c < 0x7F) {
            if (s_len < (CLI_LINE_MAX - 1U)) {
                s_line[s_len++] = (char)c;
                const char ch = (char)c;
                console_write(&ch, 1U);
            } else {
                put("\a");              /* line full */
            }
        }
        break;
    }
}

void cli_run(cli_idle_fn_t idle, uint32_t idle_ms)
{
    prompt();
    for (;;) {
        const int c = console_getc_wait(idle_ms);
        if (c >= 0) {
            feed(c);
            continue;
        }
        /* Quiet console: let the application print (received frames,
         * events). If it did, put the prompt and the half-typed line back. */
        if (idle != NULL && idle() != 0) {
            prompt();
            console_write(s_line, (uint32_t)s_len);
        }
    }
}

int cli_abort_requested(void)
{
    /* Only a Ctrl-C is taken: lines typed or pasted ahead stay queued and
     * run after the current command. */
    return console_take_ctrl_c();
}
