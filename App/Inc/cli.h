/**
 * @file    cli.h
 * @brief   Minimal line-oriented command interpreter on the console.
 *
 * Line editing: Backspace/Delete, Ctrl-C (discard line), Up arrow (recall the
 * previous line). Arguments are split on spaces; a double-quoted argument
 * keeps its spaces and is passed with its opening quote, so a command can tell
 * text ("hello world") from hex (deadbeef). Escapes inside quotes:
 * \n \r \t \\ \".
 */
#ifndef CLI_H
#define CLI_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CLI_MAX_ARGS 40

typedef int (*cli_fn_t)(int argc, char **argv);

typedef struct {
    const char *name;
    const char *usage;   /* arguments, shown by help */
    const char *help;    /* one-line description */
    cli_fn_t fn;         /* returns 0 on success, negative errno otherwise */
} cli_cmd_t;

#include <stdint.h>

/** Called by cli_run() whenever the console was quiet for idle_ms. Returns
 *  non-zero if it printed anything (the prompt and current line are redrawn). */
typedef int (*cli_idle_fn_t)(void);

/** Register the command table. */
void cli_init(const cli_cmd_t *cmds, size_t count);

/** The CLI task body: print the prompt, then read, edit and run lines forever.
 *  Commands run in the calling task. */
void cli_run(cli_idle_fn_t idle, uint32_t idle_ms);

/** Print every command with its usage and description. */
void cli_print_help(void);

/**
 * For long-running commands: returns 1 (once) if Ctrl-C arrived. Never
 * blocks. Only the Ctrl-C (and input before it) is consumed: other input
 * typed meanwhile stays queued for the CLI.
 */
int cli_abort_requested(void);

#ifdef __cplusplus
}
#endif

#endif /* CLI_H */
