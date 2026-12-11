#ifndef CF_UTIL_H
#define CF_UTIL_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

void cf_write_zeros(FILE *out, uint64_t count);

/* Write a complete buffer and leave the I/O error in errno on failure. */
bool cf_write_file(const char *path, const void *data, size_t size);

/* Reap the selected child (or any child for pid -1) and report a clean exit. */
bool cf_wait_child(pid_t pid);

/* Read compiler-evaluated layout data from a native object. */
bool cf_c_probe_begin(FILE *out);
bool cf_c_probe_marker(FILE *out, bool string);
bool cf_c_probe_u32(FILE *in, uint32_t *value);
bool cf_c_probe(void *data, bool (*write)(FILE *, void *), bool (*read)(FILE *, void *),
                bool (*compile)(const char *, const char *));

#endif
