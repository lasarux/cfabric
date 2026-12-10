static void skip_directive_space(CfStr *line) {
    while (line->len && isspace((unsigned char)*line->ptr)) {
        line->ptr++;
        line->len--;
    }
}

static CfStr directive_word(CfStr *line, int at) {
    skip_directive_space(line);
    if (!line->len) return *line;
    bool quoted = *line->ptr == '"' || *line->ptr == '\'';
    const char *start = line->ptr + quoted, *end = line->ptr + line->len;
    const char *stop = start;
    while (stop < end && (quoted ? *stop != *line->ptr : !isspace((unsigned char)*stop))) stop++;
    if (quoted && stop == end) cf_die(at, "V: unterminated quoted linker input");
    CfStr word = cf_str_between(start, stop);
    *line = cf_str_between(stop + quoted, end);
    return word;
}

static int directive_target(CfStr word) {
    static const char *const platforms[] = {
        "linux", "windows", "macos", "darwin", "ios", "freebsd", "openbsd", "netbsd", "dragonfly",
        "android", "termux", "solaris", "qnx", "haiku", "serenity", "vinix", "wasm32_emscripten",
    };
    for (size_t i = 0; i < sizeof(platforms) / sizeof(*platforms); i++) {
        const char *name = platforms[i];
        if (cf_str_eq(word, cf_str_cstr(name)))
            return strcmp(v_target_platform(), !strcmp(name, "darwin") ? "macos" : name) == 0;
    }
    if (cf_str_eq(word, CF_STR_LIT("arm64")) || cf_str_eq(word, CF_STR_LIT("aarch64")))
        return g_cf.target_arch == ARCH_ARM64;
    if (cf_str_eq(word, CF_STR_LIT("amd64")) || cf_str_eq(word, CF_STR_LIT("x64")) ||
        cf_str_eq(word, CF_STR_LIT("x86_64")))
        return g_cf.target_arch == ARCH_X64;
    return -1;
}

static bool take_directive_root(CfStr *path, CfStr marker) {
    if (path->len < marker.len || !cf_str_eq(cf_str_clip(*path, marker.len), marker)) return false;
    if (path->len > marker.len && path->ptr[marker.len] != '/') return false;
    size_t prefix = marker.len + (path->len > marker.len);
    *path = cf_str(path->ptr + prefix, path->len - prefix);
    return true;
}

static void directive_path(VParser *p, CfStr input, bool source_relative, char path[PATH_MAX], int at) {
    if (!input.len) cf_die(at, "V: expected a directive path");
    const char *root = p->program->root;
    size_t root_len = strlen(root);
    bool from_source = source_relative;
    if (take_directive_root(&input, CF_STR_LIT("@VEXEROOT"))) {
        root = v_library_root(p->program);
        root_len = strlen(root);
        if (!root_len) cf_die(at, "V: cannot expand @VEXEROOT");
        from_source = false;
    } else if (take_directive_root(&input, CF_STR_LIT("@VMODROOT"))) {
        from_source = false;
    } else if (take_directive_root(&input, CF_STR_LIT("@DIR"))) {
        from_source = true;
    } else if (input.len && *input.ptr == '/') {
        root_len = 0;
        from_source = false;
    }
    const char *source = p->program->files[p->file].path;
    if (from_source && source) {
        const char *slash = strrchr(source, '/');
        root = source;
        root_len = slash ? (size_t)(slash - source + 1) : 0;
    }
    if (!root_len && !input.len) {
        strcpy(path, ".");
        return;
    }
    const char *separator = input.len && root_len && root[root_len - 1] != '/' ? "/" : "";
    int n = snprintf(path, PATH_MAX, "%.*s%s%.*s", (int)root_len, root, separator, CF_STR_FMT(input));
    if (n < 0 || n >= PATH_MAX) cf_die(at, "V: directive path is too long");
}

static void add_source_flag(CfStr flag, const char *prefix, bool link, int at) {
    size_t leading = prefix ? strlen(prefix) : 0;
    char *arg = malloc(leading + flag.len + 1);
    if (!arg) cf_die(at, "V: cannot allocate a native build argument");
    if (leading) memcpy(arg, prefix, leading);
    cf_str_terminate(arg + leading, flag);
    char ***items = link ? &link_artifacts.data : &source_cflags.data;
    size_t *count = link ? &link_artifacts.count : &source_cflags.count;
    size_t *capacity = link ? &link_artifacts.capacity : &source_cflags.capacity;
    char **data = cf_vec_reserve(*items, capacity, *count + 1, sizeof(*data));
    if (!data) cf_die(at, "V: cannot allocate native build arguments");
    *items = data;
    data[(*count)++] = arg;
}

static void add_link_artifact(VParser *p, CfStr input, int at) {
    char path[PATH_MAX];
    directive_path(p, input, false, path, at);
    char *extension = strrchr(path, '.');
    bool object = extension && !strcmp(extension, ".o");
    if (!extension || (!object && strcmp(extension, ".a") && strcmp(extension, ".so") &&
                       strcmp(extension, ".dylib") && strcmp(extension, ".c")))
        cf_die(at, "V: unsupported #flag linker input '%s'", path);
    struct stat status;
    if (object && stat(path, &status) != 0 && errno == ENOENT) extension[1] = 'c';
    if (stat(path, &status) != 0 || !S_ISREG(status.st_mode))
        cf_die(at, "V: cannot open #flag linker input '%s'", path);
    for (size_t i = 0; i < link_artifacts.count; i++)
        if (!strcmp(link_artifacts.data[i], path)) return;
    add_source_flag(cf_str_cstr(path), NULL, true, at);
}

static bool flag_starts(CfStr flag, CfStr prefix) {
    return flag.len >= prefix.len && cf_str_eq(cf_str_clip(flag, prefix.len), prefix);
}

static void register_c_flag(VParser *p, CfStr flag, CfStr *rest, int at) {
    static const char *const prefixes[] = {"-isystem", "-iquote", "-I", "-L", "-F", "-l", "-D", "-U"};
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(*prefixes); i++) {
        CfStr prefix = cf_str_cstr(prefixes[i]);
        if (!flag_starts(flag, prefix)) continue;
        CfStr value = cf_str(flag.ptr + prefix.len, flag.len - prefix.len);
        if (!value.len) value = directive_word(rest, at);
        if (!value.len) cf_die(at, "V: #flag %s requires an argument", prefixes[i]);
        char path[PATH_MAX];
        bool library = cf_str_eq(prefix, CF_STR_LIT("-l"));
        bool link = library || cf_str_eq(prefix, CF_STR_LIT("-L")) || cf_str_eq(prefix, CF_STR_LIT("-F"));
        if (!library && prefix.ptr[1] != 'D' && prefix.ptr[1] != 'U') {
            directive_path(p, value, false, path, at);
            value = cf_str_cstr(path);
        }
        if (!link || !cli_object) add_source_flag(value, prefixes[i], link, at);
        if (cf_str_eq(prefix, CF_STR_LIT("-F"))) add_source_flag(value, "-F", false, at);
        return;
    }
    if (cf_str_eq(flag, CF_STR_LIT("-framework"))) {
        CfStr name = directive_word(rest, at);
        if (!name.len) cf_die(at, "V: #flag -framework requires a name");
        if (!cli_object) {
            add_source_flag(flag, NULL, true, at);
            add_source_flag(name, NULL, true, at);
        }
    } else if (cf_str_eq(flag, CF_STR_LIT("-pthread"))) {
        add_source_flag(flag, NULL, false, at);
        if (!cli_object) add_source_flag(flag, NULL, true, at);
    } else if (flag_starts(flag, CF_STR_LIT("-Wl,"))) {
        if (!cli_object) add_source_flag(flag, NULL, true, at);
    } else if (flag_starts(flag, CF_STR_LIT("-std=")) || flag_starts(flag, CF_STR_LIT("-W")) ||
               flag_starts(flag, CF_STR_LIT("-f")) || flag_starts(flag, CF_STR_LIT("-O")) ||
               flag_starts(flag, CF_STR_LIT("-g"))) {
        add_source_flag(flag, NULL, false, at);
    } else if (flag.ptr[0] != '-') {
        if (cli_object) cf_die(at, "V: #flag file inputs require a hosted link");
        add_link_artifact(p, flag, at);
    } else {
        cf_die(at, "V: unsupported #flag argument '%.*s'", CF_STR_FMT(flag));
    }
}

static void register_pkgconfig(VParser *p, CfStr input, int at) {
    unsigned outputs = 0;
    bool static_link = false;
    char *packages = malloc(input.len + 1);
    if (!packages) cf_die(at, "V: cannot allocate a pkg-config query");
    size_t length = 0;
    for (CfStr word; (word = directive_word(&input, at)).len;) {
        if (flag_starts(word, CF_STR_LIT("//"))) break;
        if (cf_str_eq(word, CF_STR_LIT("--cflags"))) outputs |= CF_PKG_CFLAGS;
        else if (cf_str_eq(word, CF_STR_LIT("--libs"))) outputs |= CF_PKG_LIBS;
        else if (cf_str_eq(word, CF_STR_LIT("--static"))) static_link = true;
        else {
            if (word.ptr[0] == '-') cf_die(at, "V: unsupported #pkgconfig option '%.*s'", CF_STR_FMT(word));
            if (length) packages[length++] = ' ';
            memcpy(packages + length, word.ptr, word.len);
            length += word.len;
        }
    }
    if (!length) cf_die(at, "V: #pkgconfig requires a package name");
    packages[length] = '\0';
    if (!outputs) outputs = CF_PKG_CFLAGS | CF_PKG_LIBS;
    CfPkgConfig *config = source_packages(p);
    size_t first_flag, first_lib;
    cf_pkg_config_cflags(config, &first_flag);
    cf_pkg_config_libs(config, &first_lib);
    if (static_link && (outputs & CF_PKG_LIBS)) outputs |= CF_PKG_STATIC;
    if (cf_pkg_config_query(config, packages, outputs)) {
        size_t count;
        char *const *cflags = cf_pkg_config_cflags(config, &count);
        for (size_t i = first_flag; i < count; i++)
            add_source_flag(cf_str_cstr(cflags[i]), NULL, false, at);
        if (!cli_object) {
            char *const *libs = cf_pkg_config_libs(config, &count);
            for (size_t i = first_lib; i < count; i++)
                add_source_flag(cf_str_cstr(libs[i]), NULL, true, at);
        }
    }
    free(packages);
}

static void register_c_header(VParser *p, CfStr text, int at, bool insert) {
    skip_directive_space(&text);
    if (text.len && isalpha((unsigned char)*text.ptr)) {
        CfStr rest = text;
        int target = directive_target(directive_word(&rest, at));
        if (target == 0) return;
        if (target > 0) {
            text = rest;
            skip_directive_space(&text);
        }
    }
    if (!text.len || (*text.ptr != '"' && (insert || *text.ptr != '<')))
        cf_die(at, insert ? "V: #insert requires a quoted path" :
                           "V: #include requires a quoted path or a system header");
    bool system = *text.ptr == '<';
    const char *end = text.ptr + text.len;
    const char *close = memchr(text.ptr + 1, system ? '>' : '"', text.len - 1);
    if (!close || close == text.ptr + 1) cf_die(at, "V: invalid C header name");
    CfStr header = cf_str_between(text.ptr + 1, close);
    text = cf_str_between(close + 1, end);
    skip_directive_space(&text);
    if (text.len && (text.len < 2 || memcmp(text.ptr, "//", 2)))
        cf_die(at, "V: unexpected text after C header name");
    char path[PATH_MAX];
    if (system) {
        if (header.len >= sizeof(path)) cf_die(at, "V: C header name is too long");
        cf_str_terminate(path, header);
    } else {
        char relative[PATH_MAX];
        directive_path(p, header, true, relative, at);
        if (!realpath(relative, path)) {
            if (insert || header.ptr[0] == '@' || header.ptr[0] == '/' || header.len >= sizeof(path))
                cf_die(at, "V: cannot open C header '%s'", relative);
            cf_str_terminate(path, header);
        }
    }
    if (strpbrk(path, "\"\\<>\r\n")) cf_die(at, "V: invalid character in C header path");
    if (insert) {
        struct stat status;
        if (stat(path, &status) != 0 || !S_ISREG(status.st_mode))
            cf_die(at, "V: #insert requires a regular file '%s'", path);
        v_add_bridge_insert(p->file, path, at);
    } else {
        v_add_bridge_header(p->file, path, system, at);
    }
    p->bridge_context = true;
}

static void register_directive(VParser *p) {
    int at = line(p);
    const char *start = p->lex.next;
    const char *end = start + strcspn(start, "\r\n");
    CfStr text = cf_str_between(start, end);
    CfStr directive = directive_word(&text, at);
    bool define = cf_str_eq(directive, CF_STR_LIT("define"));
    while (define && *end && end > start && end[-1] == '\\') {
        if (*end++ == '\r' && *end == '\n') end++;
        p->lex.token.line++;
        end += strcspn(end, "\r\n");
    }
    if (define) text = cf_str_between(text.ptr, end);
    p->lex.next = end;
    v_advance(&p->lex);
    bool insert = cf_str_eq(directive, CF_STR_LIT("insert"));
    if (insert || cf_str_eq(directive, CF_STR_LIT("include"))) {
        if (!p->declaring_records) register_c_header(p, text, at, insert);
        return;
    }
    if (define) {
        if (!p->declaring_records) {
            if (strspn(text.ptr, " \t") >= text.len)
                cf_die(at, "V: expected a C macro name after #define");
            v_add_bridge_define(p->file, text, at);
            p->bridge_context = true;
        }
        return;
    }
    if (cf_str_eq(directive, CF_STR_LIT("pkgconfig"))) {
        if (p->declaring_records) register_pkgconfig(p, text, at);
        return;
    }
    if (!cf_str_eq(directive, CF_STR_LIT("flag")))
        cf_die(at, "V: unsupported directive '#%.*s'", CF_STR_FMT(directive));
    if (!p->declaring_records) return;
    CfStr input = directive_word(&text, at);
    int target = directive_target(input);
    if (target == 0) return;
    if (target > 0) input = directive_word(&text, at);
    if ((!cli_input && !(g_cf.cli_flags & CLI_HOSTED)) || g_cf.target_arch != HOST_ARCH ||
        strcmp(v_target_platform(), v_host_platform()) != 0)
        cf_die(at, "V: #flag requires a hosted build for this host");
    if (!input.len) cf_die(at, "V: expected an argument after #flag");
    do {
        register_c_flag(p, input, &text, at);
        input = directive_word(&text, at);
    } while (input.len && !flag_starts(input, CF_STR_LIT("//")));
}
