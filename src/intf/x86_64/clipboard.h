#ifndef CLIPBOARD_H
#define CLIPBOARD_H

#include <stdint.h>

// SYS_CLIPBOARD (syscall.h): one text for all programs.
uint64_t clipboard_syscall(uint64_t op, uint64_t address, uint64_t length);

#endif
