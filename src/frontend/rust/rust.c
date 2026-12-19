#include "internal.h"
#include "diag.h"
#include "cfabric_ir.h"

void rust_compile_pipeline(const char *source, const char *path) {
    int64_t start = cf_now_ns();
    cf_micro_diag_set_source("rust", path, source);
    RsModule mod;
    rs_module_init(&mod);
    rs_set_parse_path(path);
    rs_parse_module(source, &mod);
    rs_mono_module(&mod);
    rs_check_module(&mod);
    rs_borrow_check_module(&mod);
    rs_fold_module(&mod);
    int64_t checked = cf_now_ns();

    cf_reset_ir();
    g_cf.str_used = 0;
    g_cf.diagnostic_file = path;
    rs_lower_module(&mod, path);
    rs_module_free(&mod);
    cf_micro_diag_clear_source();
    cf_codegen(start, checked, cf_now_ns());
}
