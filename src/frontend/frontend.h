#ifndef CF_FRONTEND_H
#define CF_FRONTEND_H

#include <stdbool.h>
#include <stddef.h>
#include "config.h"

typedef enum {
    CF_LANG_AUTO = 0,
    CF_LANG_C,
    CF_LANG_FAB,
    CF_LANG_PYTHON,
    CF_LANG_RUST,
    CF_LANG_GO,
    CF_LANG_JS,
    CF_LANG_JAVA,
    CF_LANG_PHP,
    CF_LANG_BASIC,
    CF_LANG_FORTH,
    CF_LANG_JULIA,
    CF_LANG_LUA,
    CF_LANG_R,
    CF_LANG_FORTRAN,
    CF_LANG_PASCAL,
    CF_LANG_CPP,
    CF_LANG_CSHARP,
    CF_LANG_VALA,
    CF_LANG_ZIG,
    CF_LANG_NIM,
    CF_LANG_MATLAB,
    CF_LANG_CHAPEL,
    CF_LANG_ODIN,
    CF_LANG_D,
    CF_LANG_ADA,
    CF_LANG_MOJO,
    CF_LANG_V,
    CF_LANG_TS,
    CF_LANG_TYPED_FORTH,
    CF_LANG_ASM
} CfLanguage;

CfLanguage cf_frontend_detect(const char *path);
CfLanguage cf_frontend_parse(const char *name);
const char *cf_frontend_name(CfLanguage language);
bool cf_frontend_enabled(CfLanguage language);
typedef enum { CF_FRONTEND_UNHANDLED, CF_FRONTEND_HANDLED, CF_FRONTEND_EXIT } CfFrontendOption;
bool cf_frontend_option_has_arg(const char *arg);
CfFrontendOption cf_frontend_option(int argc, char **argv, int *index);
void cf_frontend_help_topics(void);
void cf_frontend_compile(CfLanguage language, const char *source, const char *path);
void cf_assemble(const char *source, const char *path);
int cf_link_sources(CfLanguage language, const char *const *paths, int n,
                    const char *const *inc_dirs, int n_inc,
                    const char *const *defs, int n_defs, int emit_only);

#if CF_FRONTEND_VALA
void vala_compile_pipeline(const char *source, const char *path);
void vala_compile_files(const char *const *paths, int count);
void vala_clear_inputs(void);
void vala_prepare_bindings(bool posix);
#endif
#if CF_FRONTEND_V
bool v_is_source_directory(const char *path);
void v_set_output_path(const char *path, bool object);
char *const *v_link_artifacts(size_t *count);
char *const *v_source_cflags(size_t *count);
void v_start_link_source_compiles(void);
bool v_wait_link_source_compiles(void);
const char *v_link_source_object(const char *source);
void v_cleanup_link_source_compiles(void);
void v_compile_pipeline(const char *source, const char *path);
#endif
#if CF_FRONTEND_TS
void ts_compile_pipeline(const char *source, const char *path);
#endif
#if CF_FRONTEND_TYPED_FORTH
void typed_forth_compile_pipeline(const char *source, const char *path);
#endif
#if CF_LEGACY_MICRO
void micro_compile(CfLanguage language, const char *source);
#endif

#endif
