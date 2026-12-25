#pragma once

#include <stdint.h>
#include <stdbool.h>

typedef void (*command_func_t)(int argc, const char** argv);

struct CommandEntry {
    const char* name;
    command_func_t func;
};

// Entry point
void command_register(const char* name, command_func_t func);
void command_execute(const char* input);
void command_init();
void commandhandler_init();
void command_list(void);

// ===========================================
// FILE ASSOCIATIONS
// ===========================================
//
// Lets a file be invoked directly by name/path - e.g. typing
// "./tool.run" behaves like "run ./tool.run" - without every caller
// needing its own dispatch table. Two independent signals decide the
// command a bare filename resolves to when it doesn't match any
// registered command name (see command_resolve_file_association() in
// commandhandler.c):
//
//   1. An explicit extension -> command mapping, added here. ".run"
//      -> "run" is registered by default in commandhandler_init().
//   2. If no extension mapping matched, the file's own MinimaFS
//      metadata (@RUNNABLE:True@) - see the 'meta' command
//      (metacommand.c), which is how a file with a non-matching or
//      missing extension can still be made directly invokable, e.g.
//      `meta ./exec.run executable true`.
//
// This can only ever resolve to a command that is ALREADY registered
// via command_register() - it picks which registered command a bare
// filename dispatches to, it can't invent new command behaviour.
//
// Returns false if `ext` is empty/too long, `command` is empty, or
// the association table is full.
bool command_register_extension(const char* ext, const char* command);

// ===========================================
// PROCESS-BASED COMMAND EXECUTION
// ===========================================
//
// Runs a full command line ("format 0", "importmusic", ...) as its own
// kernel process instead of executing it inline on the caller's stack.
// Only one command process may be in flight at a time.

// Launches `input` as a new process. Returns the new process's PID, or 0
// if nothing was launched (unknown command, empty input, allocation
// failure, or a command process is already running - see
// command_is_running()).
uint64_t command_execute_async(const char* input);

// True if a command process launched via command_execute_async() is
// still running, as of the last command_poll_running() call.
bool command_is_running(void);

// Call periodically (e.g. once per terminal tick) to notice when the
// in-flight command process has terminated and clear the "running"
// state. Safe to call even when no command is running.
void command_poll_running(void);

// Kills the currently-running command process, if any (e.g. on Ctrl+C).
// No-op if no command is running.
void command_kill_running(void);

void command_set_last_user_pid(uint64_t pid);
// A program started with `&`: its crash or failure is reported in the
// terminal, which does not wait for it.
void command_track_background(uint64_t pid);
void command_user_process_exited(uint64_t pid, uint8_t exit_code,
                                 bool crashed, uint8_t crash_vector);
void command_kill_last_user_program(void);
void command_terminate_last_user_program(void);
bool command_has_last_user_program(void);