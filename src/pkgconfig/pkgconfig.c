#include "pkgconfig.h"
#include "cfabric_ir.h"

#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <limits.h>
#include <stdlib.h>

typedef struct {
    char **items;
    size_t count, capacity;
} Strings;

typedef struct {
    char *text;
    size_t length, capacity;
} Buffer;

typedef struct {
    char *name;
    char *version;
    char *requires;
    char *private_requires;
    char *cflags;
    char *libs;
    char *private_libs;
    unsigned emitted, probe_id;
} Package;

struct CfPkgConfig {
    Strings directories, requests, cflags, libs, optional;
    Package *packages;
    size_t count, capacity;
    unsigned probe_id;
};

static void *grow(void *memory, size_t *capacity, size_t needed, size_t size) {
    if (needed <= *capacity) return memory;
    size_t next = *capacity ? *capacity * 2 : 16;
    if (next < needed) next = needed;
    if (next > SIZE_MAX / size) cf_die(0, "pkg-config metadata is too large");
    void *result = realloc(memory, next * size);
    if (!result) cf_die(0, "cannot allocate pkg-config metadata");
    *capacity = next;
    return result;
}

static char *duplicate(const char *text, size_t length) {
    char *copy = malloc(length + 1);
    if (!copy) cf_die(0, "cannot allocate pkg-config string");
    memcpy(copy, text, length);
    copy[length] = '\0';
    return copy;
}

static bool contains(const Strings *list, const char *value) {
    for (size_t i = 0; i < list->count; i++)
        if (!strcmp(list->items[i], value)) return true;
    return false;
}

static void push(Strings *list, char *value, bool unique) {
    if (unique && contains(list, value)) {
        free(value);
        return;
    }
    list->items = grow(list->items, &list->capacity, list->count + 1, sizeof(*list->items));
    list->items[list->count++] = value;
}

static void append(Buffer *buffer, const char *text, size_t length) {
    buffer->text = grow(buffer->text, &buffer->capacity, buffer->length + length + 1, 1);
    memcpy(buffer->text + buffer->length, text, length);
    buffer->length += length;
    buffer->text[buffer->length] = '\0';
}

static char *trim(char *text) {
    while (isspace((unsigned char)*text)) text++;
    char *end = text + strlen(text);
    while (end > text && isspace((unsigned char)end[-1])) *--end = '\0';
    return text;
}

static void strip_comment(char *line) {
    char quote = 0;
    for (char *p = line; *p; p++) {
        if (*p == '\\' && p[1]) p++;
        else if (*p == quote) quote = 0;
        else if (!quote && (*p == '"' || *p == '\'')) quote = *p;
        else if (!quote && *p == '#') {
            *p = '\0';
            return;
        }
    }
}

static void add_directories(Strings *directories, const char *path) {
    while (path && *path) {
        const char *end = strchr(path, ':');
        size_t length = end ? (size_t)(end - path) : strlen(path);
        if (length) push(directories, duplicate(path, length), true);
        path = end ? end + 1 : NULL;
    }
}

#ifdef __APPLE__
/* Homebrew provides pkg-config descriptions for libraries shipped in the SDK. */
static void add_homebrew_sdk(Strings *dirs, const char *prefix) {
    char path[512], provisioned[512];
    snprintf(path, sizeof(path), "%s/Library/Homebrew/os/mac/pkgconfig", prefix);
    DIR *dir = opendir(path);
    if (!dir) return;
    unsigned latest = 0;
    for (struct dirent *entry = readdir(dir); entry; entry = readdir(dir)) {
        char *end;
        unsigned long version = strtoul(entry->d_name, &end, 10);
        if (!*end && version <= 999 && version > latest) latest = (unsigned)version;
    }
    closedir(dir);
    if (latest) {
        snprintf(provisioned, sizeof(provisioned), "%s/Library/Homebrew/os/mac/pkgconfig/%u", prefix, latest);
        add_directories(dirs, provisioned);
    }
}
#endif

CfPkgConfig *cf_pkg_config_new(void) {
    CfPkgConfig *config = calloc(1, sizeof(*config));
    if (!config) cf_die(0, "cannot allocate pkg-config state");
    add_directories(&config->directories, getenv("PKG_CONFIG_PATH"));
    const char *libdir = getenv("PKG_CONFIG_LIBDIR");
    if (libdir) {
        add_directories(&config->directories, libdir);
        return config;
    }
#ifdef __APPLE__
#if defined(__aarch64__)
    add_directories(&config->directories, "/opt/homebrew/lib/pkgconfig:/opt/homebrew/share/pkgconfig");
    add_homebrew_sdk(&config->directories, "/opt/homebrew");
#endif
    add_homebrew_sdk(&config->directories, "/usr/local/Homebrew");
#elif defined(__linux__)
#if defined(__aarch64__)
    add_directories(&config->directories, "/usr/lib/aarch64-linux-gnu/pkgconfig");
#elif defined(__x86_64__)
    add_directories(&config->directories, "/usr/lib/x86_64-linux-gnu/pkgconfig");
#elif defined(__riscv) && __riscv_xlen == 64
    add_directories(&config->directories, "/usr/lib/riscv64-linux-gnu/pkgconfig");
#endif
    add_directories(&config->directories, "/usr/lib64/pkgconfig");
#endif
    add_directories(&config->directories, "/usr/local/lib/pkgconfig:/usr/local/share/pkgconfig:"
                                          "/usr/lib/pkgconfig:/usr/share/pkgconfig");
    return config;
}

static void free_strings(Strings list) {
    for (size_t i = 0; i < list.count; i++) free(list.items[i]);
    free(list.items);
}

void cf_pkg_config_free(CfPkgConfig *config) {
    if (!config) return;
    for (size_t i = 0; i < config->count; i++) {
        Package *pkg = &config->packages[i];
        free(pkg->name);
        free(pkg->version);
        free(pkg->requires);
        free(pkg->private_requires);
        free(pkg->cflags);
        free(pkg->libs);
        free(pkg->private_libs);
    }
    free(config->packages);
    free_strings(config->directories);
    free_strings(config->requests);
    free_strings(config->cflags);
    free_strings(config->libs);
    free_strings(config->optional);
    free(config);
}

void cf_pkg_config_add(CfPkgConfig *config, const char *package) {
    if (!*package || package[0] == '-') cf_die(0, "--pkg requires a package name");
    push(&config->requests, duplicate(package, strlen(package)), true);
}

void cf_pkg_config_allow_missing(CfPkgConfig *config, const char *package) {
    push(&config->optional, duplicate(package, strlen(package)), true);
}

typedef struct {
    const char *key;
    const char *value;
    bool variable;
} Entry;

static char *expand(const Entry *entries, size_t count, const char *text, const char *path, unsigned depth) {
    if (depth == 64) cf_die(0, "recursive pkg-config variable in '%s'", path);
    Buffer value = {0};
    for (const char *p = text; *p;) {
        const char *start = strstr(p, "$" "{");
        if (!start) {
            append(&value, p, strlen(p));
            break;
        }
        append(&value, p, (size_t)(start - p));
        const char *end = strchr(start + 2, '}');
        if (!end) cf_die(0, "unterminated pkg-config variable in '%s'", path);
        CfStr key = cf_str_between(start + 2, end);
        for (size_t i = count; i > 0; i--) {
            const Entry *entry = &entries[i - 1];
            if (!entry->variable || !cf_str_eq(key, cf_str_cstr(entry->key))) continue;
            char *part = expand(entries, count, entry->value, path, depth + 1);
            append(&value, part, strlen(part));
            free(part);
            break;
        }
        p = end + 1;
    }
    return value.text ? value.text : duplicate("", 0);
}

static char *field(const Entry *entries, size_t count, const char *key, const char *path) {
    for (size_t i = count; i > 0; i--)
        if (!entries[i - 1].variable && !strcmp(key, entries[i - 1].key))
            return expand(entries, count, entries[i - 1].value, path, 0);
    return duplicate("", 0);
}

static void read_package(Package *pkg, FILE *file, const char *directory, const char *path) {
    Buffer source = {0};
    char chunk[4096];
    size_t bytes;
    while ((bytes = fread(chunk, 1, sizeof(chunk), file)) != 0)
        append(&source, chunk, bytes);
    if (ferror(file)) cf_die(0, "cannot read pkg-config file '%s'", path);
    fclose(file);
    if (!source.text) cf_die(0, "empty pkg-config file '%s'", path);

    /* Strip continuations before splitting the buffer into entries. */
    char *output = source.text;
    for (const char *p = source.text; *p;) {
        if (p[0] == '\\' && p[1] == '\n') { p += 2; continue; }
        if (p[0] == '\\' && p[1] == '\r' && p[2] == '\n') { p += 3; continue; }
        *output++ = *p++;
    }
    *output = '\0';

    size_t count = 0, capacity = 0;
    Entry *entries = NULL;
    for (char *p = source.text; p;) {
        char *next = strchr(p, '\n');
        if (next) *next++ = '\0';
        strip_comment(p);
        char *line = trim(p);
        p = next;
        if (!*line || *line == '#') continue;
        char *separator = strpbrk(line, "=:");
        if (!separator) continue;
        bool variable = *separator == '=';
        *separator = '\0';
        entries = grow(entries, &capacity, count + 1, sizeof(*entries));
        entries[count++] = (Entry){trim(line), trim(separator + 1), variable};
    }
    const char *sysroot = getenv("PKG_CONFIG_SYSROOT_DIR");
    entries = grow(entries, &capacity, count + 2, sizeof(*entries));
    entries[count++] = (Entry){"pcfiledir", directory, true};
    entries[count++] = (Entry){"pc_sysrootdir", sysroot && *sysroot ? sysroot : "/", true};
    pkg->version = field(entries, count, "Version", path);
    pkg->requires = field(entries, count, "Requires", path);
    pkg->private_requires = field(entries, count, "Requires.private", path);
    pkg->cflags = field(entries, count, "Cflags", path);
    pkg->libs = field(entries, count, "Libs", path);
    pkg->private_libs = field(entries, count, "Libs.private", path);
    free(entries);
    free(source.text);
}

static bool package_char(unsigned char c) {
    return isalnum(c) || c == '_' || c == '-' || c == '.' || c == '+';
}

static size_t load_package(CfPkgConfig *config, CfStr name) {
    for (size_t i = 0; i < config->count; i++)
        if (cf_str_eq(name, cf_str_cstr(config->packages[i].name))) return i;
    for (size_t i = 0; i < config->directories.count; i++) {
        const char *directory = config->directories.items[i];
        Buffer path = {0};
        append(&path, directory, strlen(directory));
        append(&path, "/", 1);
        append(&path, name.ptr, name.len);
        append(&path, ".pc", 3);
        FILE *file = fopen(path.text, "r");
        if (!file) {
            free(path.text);
            continue;
        }
        config->packages = grow(config->packages, &config->capacity, config->count + 1, sizeof(Package));
        size_t id = config->count++;
        Package *pkg = &config->packages[id];
        *pkg = (Package){.name = duplicate(name.ptr, name.len)};
        read_package(pkg, file, directory, path.text);
        free(path.text);
        return id;
    }
    return SIZE_MAX;
}

static int version_compare(CfStr a, CfStr b) {
    size_t i = 0, j = 0;
    while (i < a.len || j < b.len) {
        while (i < a.len && !isalnum((unsigned char)a.ptr[i])) {
            if (a.ptr[i] == '~') break;
            i++;
        }
        while (j < b.len && !isalnum((unsigned char)b.ptr[j])) {
            if (b.ptr[j] == '~') break;
            j++;
        }
        if ((i < a.len && a.ptr[i] == '~') || (j < b.len && b.ptr[j] == '~')) {
            if (i == a.len || a.ptr[i] != '~') return 1;
            if (j == b.len || b.ptr[j] != '~') return -1;
            i++;
            j++;
            continue;
        }
        if (i == a.len || j == b.len) break;
        bool digits = isdigit((unsigned char)a.ptr[i]) != 0;
        if ((isdigit((unsigned char)b.ptr[j]) != 0) != digits)
            return digits ? 1 : -1;
        size_t ai = i, bj = j;
        if (digits) {
            while (i < a.len && isdigit((unsigned char)a.ptr[i])) i++;
            while (j < b.len && isdigit((unsigned char)b.ptr[j])) j++;
            while (ai < i && a.ptr[ai] == '0') ai++;
            while (bj < j && b.ptr[bj] == '0') bj++;
            if (i - ai != j - bj) return i - ai > j - bj ? 1 : -1;
        } else {
            while (i < a.len && isalpha((unsigned char)a.ptr[i])) i++;
            while (j < b.len && isalpha((unsigned char)b.ptr[j])) j++;
        }
        size_t al = i - ai, bl = j - bj;
        int result = memcmp(a.ptr + ai, b.ptr + bj, al < bl ? al : bl);
        if (result) return result;
        if (al != bl) return al > bl ? 1 : -1;
    }
    return (i < a.len) - (j < b.len);
}

static bool collect(CfPkgConfig *config, const char *requires, unsigned outputs, bool probing);

static void collect_flags(Strings *flags, const char *line) {
    const char *sysroot = getenv("PKG_CONFIG_SYSROOT_DIR");
    const char *p = line;
    while (*p) {
        while (isspace((unsigned char)*p)) p++;
        if (!*p || *p == '#') break;
        Buffer word = {0};
        char quote = 0;
        while (*p && (quote || !isspace((unsigned char)*p))) {
            if (*p == '\\' && quote != '\'') {
                p++;
                if (!*p) cf_die(0, "incomplete escape in pkg-config flags");
                append(&word, p++, 1);
            } else if (*p == quote || (!quote && (*p == '"' || *p == '\''))) {
                quote = quote ? 0 : *p;
                p++;
            } else {
                append(&word, p++, 1);
            }
        }
        if (quote) cf_die(0, "unterminated quote in pkg-config flags");
        if (!word.length) continue;
        if (sysroot && *sysroot && strcmp(sysroot, "/") && word.length > 2 &&
            word.text[0] == '-' && (word.text[1] == 'I' || word.text[1] == 'L') &&
            word.text[2] == '/' && strncmp(word.text + 2, sysroot, strlen(sysroot))) {
            Buffer prefixed = {0};
            append(&prefixed, word.text, 2);
            append(&prefixed, sysroot, strlen(sysroot));
            append(&prefixed, word.text + 2, word.length - 2);
            free(word.text);
            word = prefixed;
        }
        bool unique = word.text[0] == '-' && word.length > 2 && strchr("ILlDU", word.text[1]);
        push(flags, word.text, unique);
    }
}

static void visit(CfPkgConfig *config, size_t id, unsigned outputs) {
    Package *pkg = &config->packages[id];
    unsigned fresh = outputs & ~pkg->emitted;
    if (!fresh) return;
    pkg->emitted |= fresh;
    if (fresh & CF_PKG_CFLAGS) collect_flags(&config->cflags, pkg->cflags);
    if (fresh & CF_PKG_LIBS) collect_flags(&config->libs, pkg->libs);
    if (fresh & CF_PKG_STATIC) collect_flags(&config->libs, pkg->private_libs);
    const char *requires = pkg->requires, *private_requires = pkg->private_requires;
    if (fresh & CF_PKG_STATIC) fresh |= CF_PKG_LIBS;
    collect(config, requires, fresh, false);
    unsigned private_outputs = fresh & CF_PKG_CFLAGS;
    if (fresh & CF_PKG_STATIC) private_outputs |= CF_PKG_LIBS | CF_PKG_STATIC;
    if (private_outputs) collect(config, private_requires, private_outputs, false);
}

static bool matches(CfStr op, int order) {
    if (cf_str_eq(op, CF_STR_LIT("="))) return order == 0;
    if (cf_str_eq(op, CF_STR_LIT("!="))) return order != 0;
    if (cf_str_eq(op, CF_STR_LIT("<"))) return order < 0;
    if (cf_str_eq(op, CF_STR_LIT(">"))) return order > 0;
    if (cf_str_eq(op, CF_STR_LIT("<="))) return order <= 0;
    if (cf_str_eq(op, CF_STR_LIT(">="))) return order >= 0;
    cf_die(0, "invalid pkg-config version operator '%.*s'", CF_STR_FMT(op));
}

static bool collect(CfPkgConfig *config, const char *requires, unsigned outputs, bool probing) {
    const char *p = requires;
    while (*p) {
        while (*p == ',' || isspace((unsigned char)*p)) p++;
        if (!*p) break;
        const char *start = p;
        while (package_char((unsigned char)*p)) p++;
        if (p == start || *start == '-') {
            if (probing) return false;
            cf_die(0, "invalid pkg-config dependency near '%s'", p);
        }
        CfStr name = cf_str_between(start, p);
        size_t id = load_package(config, name);
        while (isspace((unsigned char)*p)) p++;
        if (id == SIZE_MAX) {
            if (probing) return false;
            bool versioned = *p && strchr("<>=!", *p);
            bool optional = false;
            for (size_t i = 0; !versioned && i < config->optional.count; i++)
                optional |= cf_str_eq(name, cf_str_cstr(config->optional.items[i]));
            if (optional) continue;
            cf_die(0, "pkg-config package '%.*s' was not found", CF_STR_FMT(name));
        }
        if (*p && strchr("<>=!", *p)) {
            start = p++;
            if (*p == '=') p++;
            CfStr op = cf_str_between(start, p);
            while (isspace((unsigned char)*p)) p++;
            start = p;
            while (*p && *p != ',' && !isspace((unsigned char)*p)) p++;
            CfStr required = cf_str_between(start, p);
            const char *version = config->packages[id].version;
            if (!required.len || !*version || !matches(op, version_compare(cf_str_cstr(version), required))) {
                if (probing) return false;
                cf_die(0, "pkg-config found '%.*s' %s, but requires %.*s %.*s",
                       CF_STR_FMT(name), version, CF_STR_FMT(op), CF_STR_FMT(required));
            }
        }
        if (probing) {
            Package *pkg = &config->packages[id];
            if (pkg->probe_id == config->probe_id) continue;
            pkg->probe_id = config->probe_id;
            const char *public_deps = pkg->requires, *private_deps = pkg->private_requires;
            if (!collect(config, public_deps, 0, true) || !collect(config, private_deps, 0, true)) return false;
        } else {
            visit(config, id, outputs);
        }
    }
    return true;
}

void cf_pkg_config_resolve(CfPkgConfig *config) {
    for (size_t i = 0; i < config->requests.count; i++)
        collect(config, config->requests.items[i], CF_PKG_CFLAGS | CF_PKG_LIBS, false);
}

bool cf_pkg_config_query(CfPkgConfig *config, const char *packages, unsigned outputs) {
    if (!++config->probe_id) {
        for (size_t i = 0; i < config->count; i++) config->packages[i].probe_id = 0;
        config->probe_id = 1;
    }
    if (!*packages || !collect(config, packages, 0, true)) return false;
    if (outputs) collect(config, packages, outputs, false);
    return true;
}

bool cf_pkg_config_has(const CfPkgConfig *config, const char *package) {
    for (size_t i = 0; config && i < config->count; i++)
        if ((config->packages[i].emitted & CF_PKG_LIBS) && !strcmp(config->packages[i].name, package)) return true;
    return false;
}

char *const *cf_pkg_config_cflags(const CfPkgConfig *config, size_t *count) {
    *count = config ? config->cflags.count : 0;
    return config ? config->cflags.items : NULL;
}

char *const *cf_pkg_config_requests(const CfPkgConfig *config, size_t *count) {
    *count = config ? config->requests.count : 0;
    return config ? config->requests.items : NULL;
}

char *const *cf_pkg_config_libs(const CfPkgConfig *config, size_t *count) {
    *count = config ? config->libs.count : 0;
    return config ? config->libs.items : NULL;
}

static void *load_library(const Strings *dirs, const char *filename) {
    for (size_t i = 0; i < dirs->count; i++) {
        const char *directory = dirs->items[i];
        Buffer path = {0};
        append(&path, directory, strlen(directory));
        append(&path, "/", 1);
        append(&path, filename, strlen(filename));
        void *handle = dlopen(path.text, RTLD_LAZY | RTLD_GLOBAL);
        free(path.text);
        if (handle) return handle;
    }
    return dlopen(filename, RTLD_LAZY | RTLD_GLOBAL);
}

void cf_pkg_config_load(const CfPkgConfig *config) {
    if (!config) return;
    Strings dirs = {0};
    for (size_t i = 0; i < config->libs.count; i++) {
        const char *flag = config->libs.items[i];
        if (strncmp(flag, "-L", 2)) continue;
        const char *path = flag + 2;
        if (!*path && i + 1 < config->libs.count) path = config->libs.items[++i];
        push(&dirs, duplicate(path, strlen(path)), true);
    }
    for (size_t i = 0; i < config->libs.count; i++) {
        const char *flag = config->libs.items[i];
        if (!strcmp(flag, "-L")) {
            i++;
            continue;
        }
        if (!strncmp(flag, "-l", 2)) {
            const char *name = flag + 2;
            if (!*name && i + 1 < config->libs.count) name = config->libs.items[++i];
            Buffer file = {0};
            if (*name == ':') {
                append(&file, name + 1, strlen(name + 1));
            } else {
                append(&file, "lib", 3);
                append(&file, name, strlen(name));
#ifdef __APPLE__
                append(&file, ".dylib", 6);
#else
                append(&file, ".so", 3);
#endif
            }
            void *handle = load_library(&dirs, file.text);
#if defined(__linux__)
            /* Some glibc development names are linker scripts. */
            if (!handle) {
                static const struct { const char *name, *soname; } system[] = {
                    {"c", "libc.so.6"}, {"m", "libm.so.6"}, {"dl", "libdl.so.2"},
                    {"pthread", "libpthread.so.0"}, {"rt", "librt.so.1"},
                };
                for (size_t j = 0; j < sizeof(system) / sizeof(*system); j++) {
                    if (!strcmp(system[j].name, name)) {
                        handle = load_library(&dirs, system[j].soname);
                        break;
                    }
                }
            }
#endif
            if (!handle) cf_die(0, "cannot load package library '%s': %s", file.text, dlerror());
            free(file.text);
        } else if (flag[0] == '/' && (strstr(flag, ".dylib") || strstr(flag, ".so"))) {
            if (!dlopen(flag, RTLD_LAZY | RTLD_GLOBAL))
                cf_die(0, "cannot load package library '%s': %s", flag, dlerror());
#ifdef __APPLE__
        } else if (!strcmp(flag, "-framework") && i + 1 < config->libs.count) {
            const char *name = config->libs.items[++i];
            char path[PATH_MAX];
            snprintf(path, sizeof(path), "/System/Library/Frameworks/%s.framework/%s", name, name);
            if (!dlopen(path, RTLD_LAZY | RTLD_GLOBAL))
                cf_die(0, "cannot load package framework '%s': %s", name, dlerror());
#endif
        }
    }
    for (size_t i = 0; i < dirs.count; i++) free(dirs.items[i]);
    free(dirs.items);
}
