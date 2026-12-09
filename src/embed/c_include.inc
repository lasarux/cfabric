/* Embedded build: #include text comes from the embedder, never from the file
 * system.  Included by c_lexer.c. */
static bool embed_join_path(PpBuffer *path, CfStr dir, CfStr name) {
    path->len = 0;
    pp_append(path, dir);
    if (dir.len && dir.ptr[dir.len - 1] != '/') pp_append(path, CF_STR_LIT("/"));
    pp_append(path, name);
    pp_reserve(path, 1);
    path->data[path->len] = '\0';
    return true;
}

static bool embed_include_file(CfStr name, CfStr dir, bool quoted, int depth, int line) {
    PpBuffer *path_buf = &s_inc_paths[depth];
    const char *text = NULL;
    size_t length = 0;
    if (quoted && dir.len && embed_join_path(path_buf, dir, name))
        text = cf_embed_load_header(path_buf->data, &length);
    for (uint32_t i = 0; !text && i < cf_embed_include_dir_count(); i++) {
        embed_join_path(path_buf, cf_str_cstr(cf_embed_include_dir(i)), name);
        text = cf_embed_load_header(path_buf->data, &length);
    }
    if (!text) return false;
    if (depth >= MAX_INC_DEPTH)
        cf_die(line, "#include nesting depth exceeded (%d)", MAX_INC_DEPTH);
    const char *path = path_buf->data;
    const char *slash = strrchr(path, '/');
    CfStr child_dir = slash ? cf_str_between(path, slash == path ? slash + 1 : slash) : CF_STR_LIT("");
    PpBuffer *input = &s_inc_text[depth];
    input->len = 0;
    pp_append(input, cf_str(text, length));
    pp_reserve(input, 1);
    input->data[input->len] = '\0';
    if (strlen(input->data) != length)
        cf_die(line, "included file \"%.*s\" contains a NUL byte", CF_STR_FMT(name));
    uint16_t parent = cf_embed_enter_file(path);
    preprocess_text(input->data, depth + 1, child_dir, false);
    cf_embed_leave_file(parent);
    return true;
}
