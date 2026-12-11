#ifndef CF_V_CBRIDGE_H
#define CF_V_CBRIDGE_H

#include "cf_str.h"
#include <stdio.h>
#include <sys/types.h>

void v_reset_header_bridges(void);
void v_add_bridge_header(uint16_t file, const char *path, bool system, int line);
void v_add_bridge_insert(uint16_t file, const char *path, int line);
void v_add_bridge_define(uint16_t file, CfStr definition, int line);
void v_use_header_bridge(uint16_t file, uint16_t external, CfStr name, bool constant, bool address, int line);
void v_use_bound_header_bridge(uint16_t file, uint16_t external, CfStr name, const CfStr *arguments, int line);
void v_use_c_global(uint16_t file, uint16_t external, CfStr type, CfStr initializer, bool c_typedef, int line);
size_t v_header_bridge_units(void);
bool v_write_header_bridges(FILE *out, size_t unit);
bool v_spawn_native_c(const char *source, const char *object, pid_t *pid);
bool v_wait_native_c(pid_t pid);
bool v_compile_native_c(const char *source, const char *object);

typedef struct {
    CfStr name;
    uint32_t size, offset;
} VCLayoutField;

bool v_probe_c_record(const uint16_t *files, size_t file_count, CfStr name, bool c_typedef, VCLayoutField *fields, size_t count,
                      uint32_t *size, uint32_t *alignment);
bool v_probe_c_integer(const uint16_t *files, size_t count, CfStr name, uint64_t *bits, bool *is_unsigned);

#endif
