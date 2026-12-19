#include "frontend.h"
#include "cfabric_ir.h"

#if CF_FRONTEND_FAB
#include "fab/fab.h"
#endif
#if CF_FRONTEND_VALA
#include "vala/cli.h"
#endif

#include <strings.h>

typedef struct {
    const char *name;
    const char *extensions[4];
    const char *aliases[4];
} Language;

static const Language languages[] = {
    [CF_LANG_C]       = {"c",          {".c", ".h", ".i"}, {0}},
    [CF_LANG_FAB]     = {"fab",        {".fab"}, {0}},
    [CF_LANG_VALA]    = {"vala",       {".vala"}, {"microvala"}},
    [CF_LANG_PYTHON]  = {"micropython", {".py"}, {"py", "python"}},
    [CF_LANG_RUST]    = {"microrust",   {".rs"}, {"rs", "rust"}},
    [CF_LANG_GO]      = {"microgo",     {".go"}, {"go"}},
    [CF_LANG_JS]      = {"microjs",     {".js"}, {"js"}},
    [CF_LANG_JAVA]    = {"microjava",   {".java"}, {"java"}},
    [CF_LANG_PHP]     = {"microphp",    {".php"}, {"php"}},
    [CF_LANG_BASIC]   = {"microbasic",  {".bas"}, {"bas", "basic"}},
    [CF_LANG_FORTH]   = {"microforth",  {".fs", ".fth", ".4th"}, {"forth"}},
    [CF_LANG_JULIA]   = {"microjulia",  {".jl"}, {"jl", "julia"}},
    [CF_LANG_LUA]     = {"microlua",    {".lua"}, {"lua"}},
    [CF_LANG_R]       = {"micror",      {".r"}, {"r"}},
    [CF_LANG_FORTRAN] = {"microfortran",{".f90", ".f"}, {"f90", "fortran"}},
    [CF_LANG_PASCAL]  = {"micropascal", {".pas"}, {"pas", "pascal"}},
    [CF_LANG_CPP]     = {"microcpp",    {".cpp", ".cc", ".cxx"}, {"cpp", "c++"}},
    [CF_LANG_CSHARP]  = {"microcsharp", {".cs"}, {"cs", "csharp"}},
    [CF_LANG_ZIG]     = {"microzig",    {".zig"}, {"zig"}},
    [CF_LANG_NIM]     = {"micronim",    {".nim"}, {"nim"}},
    [CF_LANG_MATLAB]  = {"micromatlab", {".m"}, {"m", "matlab"}},
    [CF_LANG_CHAPEL]  = {"microchapel", {".chpl"}, {"chpl", "chapel"}},
    [CF_LANG_ODIN]    = {"microodin",   {".odin"}, {"odin"}},
    [CF_LANG_D]       = {"microd",      {".d"}, {"d", "dlang"}},
    [CF_LANG_ADA]     = {"microada",    {".adb", ".ads"}, {"ada"}},
    [CF_LANG_MOJO]    = {"micromojo",   {".mojo"}, {"mojo"}},
    [CF_LANG_V]       = {"v",           {".v"}, {"vlang"}},
    [CF_LANG_TS]      = {"ts",         {".ts"}, {"typescript"}},
    [CF_LANG_TYPED_FORTH] = {"tforth", {".tforth", ".forth"}, {"typed-forth"}},
    [CF_LANG_LISP]    = {"lisp",       {".lisp"}, {0}},
    [CF_LANG_SWIFT]   = {"swift",      {".swift"}, {"swift"}},
    [CF_LANG_HOLYC]   = {"holyc",      {".hc", ".holyc"}, {"hc"}},
    [CF_LANG_ASM]     = {"asm",        {".s"}, {"assembly"}},
};

#define LANGUAGE_COUNT (sizeof(languages) / sizeof(*languages))

bool cf_frontend_option_has_arg(const char *arg) {
#if CF_FRONTEND_VALA
    return vala_cli_option_has_arg(arg);
#else
    (void)arg;
    return false;
#endif
}

CfFrontendOption cf_frontend_option(int argc, char **argv, int *index) {
#if CF_FRONTEND_HOLYC
    if (!strcmp(argv[*index], "-std=holyc") || !strcmp(argv[*index], "-std=holyc-lang")) {
        g_cf.holyc_core = !strcmp(argv[*index], "-std=holyc");
        return CF_FRONTEND_HANDLED;
    }
#endif
#if CF_FRONTEND_V
    if (!strcmp(argv[*index], "--help-v")) {
        fprintf(stderr,
            "CFabric V options\n"
            "  cfabric [options] <file.v|directory> [program arguments]\n"
            "  --lang=v -e <source>      Run inline V source\n"
            "  -D <name>                Enable a custom V define\n"
            "  -D <name>=<value>        Override a compile-time $d default\n"
            "  --exe -o <path>          Emit a native executable\n"
            "  -c -o <path>             Emit a native object (can be archived with ar)\n"
            "  -shared -o <path>        Link a native shared library\n"
            "\n"
            "Standard library lookup after project modules:\n"
            "  VLIBROOT                 Use this directory as vlib\n"
            "  VROOT                    Use vlib under this V checkout\n"
            "  v env VROOT              Find the checkout using v on PATH by default\n");
        return CF_FRONTEND_EXIT;
    }
#endif
#if CF_FRONTEND_VALA
    return vala_cli_option(argc, argv, index);
#else
    (void)argc;
    (void)argv;
    (void)index;
    return CF_FRONTEND_UNHANDLED;
#endif
}

void cf_frontend_help_topics(void) {
#if CF_FRONTEND_HOLYC
    fprintf(stderr, "  -std=holyc|holyc-lang  HolyC core or extended syntax (default: holyc-lang)\n");
#endif
#if CF_FRONTEND_VALA
    vala_cli_help_topic();
#endif
#if CF_FRONTEND_V
    fprintf(stderr, "  --help-v               Show V frontend and library options\n");
#endif
}

bool cf_frontend_enabled(CfLanguage language) {
    switch (language) {
    case CF_LANG_AUTO: case CF_LANG_ASM: return true;
    case CF_LANG_C: return CF_FRONTEND_C;
    case CF_LANG_FAB: return CF_FRONTEND_FAB;
    case CF_LANG_VALA: return CF_FRONTEND_VALA;
    case CF_LANG_V: return CF_FRONTEND_V;
    case CF_LANG_TS: return CF_FRONTEND_TS;
    case CF_LANG_TYPED_FORTH: return CF_FRONTEND_TYPED_FORTH;
    case CF_LANG_LISP: return CF_FRONTEND_LISP;
    case CF_LANG_HOLYC: return CF_FRONTEND_HOLYC;
    case CF_LANG_SWIFT: return CF_FRONTEND_SWIFT;
    case CF_LANG_RUST: return CF_FRONTEND_RUST;
    default: return CF_LEGACY_MICRO && (unsigned)language < LANGUAGE_COUNT;
    }
}

CfLanguage cf_frontend_detect(const char *path) {
    const char *suffix = path ? strrchr(path, '.') : NULL;
    if (suffix) {
        for (size_t i = 1; i < LANGUAGE_COUNT; i++) {
            for (size_t j = 0; languages[i].extensions[j]; j++) {
                if (strcasecmp(suffix, languages[i].extensions[j])) continue;
                if (i == CF_LANG_TS && !CF_FRONTEND_TS && CF_LEGACY_MICRO)
                    return CF_LANG_JS;
                return (CfLanguage)i;
            }
        }
    }
#if CF_FRONTEND_V
    if (v_is_source_directory(path)) return CF_LANG_V;
#endif
    if (CF_FRONTEND_C) return CF_LANG_C;
    if (CF_FRONTEND_VALA) return CF_LANG_VALA;
    if (!CF_FRONTEND_TS && CF_FRONTEND_V) return CF_LANG_V;
    if (!CF_FRONTEND_TS && CF_FRONTEND_HOLYC) return CF_LANG_HOLYC;
    return CF_LANG_TS;
}

CfLanguage cf_frontend_parse(const char *name) {
    for (size_t i = 1; i < LANGUAGE_COUNT; i++) {
        if (!strcmp(name, languages[i].name)) return (CfLanguage)i;
        for (size_t j = 0; languages[i].aliases[j]; j++)
            if (!strcmp(name, languages[i].aliases[j])) return (CfLanguage)i;
    }
    return CF_LANG_AUTO;
}

const char *cf_frontend_name(CfLanguage language) {
    return language > CF_LANG_AUTO && (unsigned)language < LANGUAGE_COUNT ?
        languages[language].name : "auto";
}

void cf_frontend_compile(CfLanguage language, const char *source, const char *path) {
    (void)path;
    if (language == CF_LANG_AUTO) language = cf_frontend_detect(NULL);
#if CF_FRONTEND_VALA
    if ((g_cf.cli_flags & CLI_CHECKED_VIEWS) && language != CF_LANG_VALA)
        cf_die(0, "--checked-views is only supported by the Vala frontend");
#endif
    if (g_cf.cli_flags & CLI_CHECKED) {
        if (!CF_FRONTEND_CHECKED_C) cf_die(0, "checked C was disabled at build time");
        if (language != CF_LANG_C) cf_die(0, "--checked is only supported by the C frontend");
    }
    if ((g_cf.cli_flags & CLI_OVERFLOW) &&
        ((language != CF_LANG_C && language != CF_LANG_TYPED_FORTH) || (g_cf.cli_flags & CLI_CHECKED)))
        cf_die(0, "--overflow-checks requires the ordinary C frontend or TForth and cannot be combined with --checked");
    if (!cf_frontend_enabled(language))
        cf_die(0, "frontend '%s' was disabled at build time", cf_frontend_name(language));
    if (CF_DEBUG) CF_DEBUG->generated = language != CF_LANG_C;
    switch (language) {
#if CF_FRONTEND_HOLYC
    case CF_LANG_HOLYC: holyc_compile_pipeline(source, path); return;
#endif
    case CF_LANG_ASM: cf_assemble(source, path); return;
#if CF_FRONTEND_C
    case CF_LANG_C: cf_compile_pipeline(source); return;
#endif
#if CF_FRONTEND_FAB
    case CF_LANG_FAB: fab_compile_pipeline(source); return;
#endif
#if CF_FRONTEND_VALA
    case CF_LANG_VALA: vala_compile_pipeline(source, path); return;
#endif
#if CF_FRONTEND_V
    case CF_LANG_V: v_compile_pipeline(source, path); return;
#endif
#if CF_FRONTEND_TS
    case CF_LANG_TS: ts_compile_pipeline(source, path); return;
#endif
#if CF_FRONTEND_TYPED_FORTH
    case CF_LANG_TYPED_FORTH: typed_forth_compile_pipeline(source, path); return;
#endif
#if CF_FRONTEND_LISP
    case CF_LANG_LISP: lisp_compile_pipeline(source, path); return;
#endif
#if CF_FRONTEND_SWIFT
    case CF_LANG_SWIFT: swift_compile_pipeline(source, path); return;
#endif
#if CF_FRONTEND_RUST
    case CF_LANG_RUST: rust_compile_pipeline(source, path); return;
#endif
    default:
#if CF_LEGACY_MICRO
        micro_compile(language, source, path);
#else
        cf_die(0, "no frontend for '%s'", cf_frontend_name(language));
#endif
        return;
    }
}
