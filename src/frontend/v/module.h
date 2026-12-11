#ifndef CF_V_MODULE_H
#define CF_V_MODULE_H

#include "cfabric_ir.h"
#include "lexer.h"

#include <limits.h>

#define V_MAX_FILES 512
#define V_MAX_MODULES 128
#define V_BUILTIN_NAMESPACE (V_MAX_MODULES + 2)
#define V_MATH_MODULE UINT16_MAX

typedef struct {
    CfStr name;
    uint16_t module;
    bool member;
} VImport;

typedef struct {
    char *path, *owned_source;
    VLexer declarations;
    VImport *imports;
    size_t import_count, import_capacity;
    uint32_t manifest_literal;
    uint16_t module;
    bool builtin_imports_bound;
} VFile;

typedef struct {
    char *directory;
    CfStr name;
} VModule;

typedef struct {
    char *path;
    uint32_t offset;
} VManifestLiteral;

typedef struct {
    char *path;
    char *source;
    int file;
} VBuiltinEntry;

typedef struct {
    CfStr name, receiver;
    VLexer declaration;
    int kind, file;
    bool local;
} VBuiltinMatch;

typedef struct {
    char *directory;
    char **paths;
    size_t path_count;
    VBuiltinEntry *entries;
    size_t entry_count, entry_capacity;
    VBuiltinMatch *matches;
    size_t match_count, match_capacity;
} VBuiltinCache;

typedef struct {
    char root[PATH_MAX];
    char vlib[PATH_MAX], vlib_project_root[PATH_MAX];
    char project_name[CF_IDENT_SIZE], base_url[PATH_MAX];
    bool manifest_read, vlib_checked;
    VFile files[V_MAX_FILES];
    VModule modules[V_MAX_MODULES];
    VManifestLiteral *manifests;
    size_t manifest_count, manifest_capacity;
    VBuiltinCache builtin;
    uint16_t file_count, module_count;
} VProgram;

typedef bool (*VCondition)(void *context, VLexer condition);
void v_load_program(VProgram *program, const char *path, const char *source,
                    VCondition test_condition, void *context);
void v_skip_imports(VLexer *lex);
void v_check_output(const VProgram *program, const char *path);
void v_free_program(VProgram *program);
int v_find_import(const VFile *file, CfStr name, bool member);
bool v_source_override(const char *common, const char *specialized);
uint32_t v_manifest_literal(VProgram *program, uint16_t file, int line);
bool v_has_define(CfStr name);
const char *v_library_root(VProgram *program);
int v_find_builtin_function(VProgram *program, CfStr name, CfStr receiver, bool local,
                            VLexer *declaration);
int v_find_builtin_record(VProgram *program, CfStr name, bool local, VLexer *declaration);
int v_find_builtin_enum(VProgram *program, CfStr name, bool local, VLexer *declaration);
int v_find_builtin_constant(VProgram *program, CfStr name, bool local, VLexer *declaration);
void v_bind_builtin_imports(VProgram *program, uint16_t file, VCondition test_condition, void *context);
int v_find_builtin_c_function(VProgram *program, CfStr name, VCondition test_condition,
                              void *context, VLexer *declaration);
const char *v_host_platform(void);
const char *v_target_platform(void);
int v_platform_match(CfStr name);
bool v_target_bsd(void);

#endif
