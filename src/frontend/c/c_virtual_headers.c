/* Hosted virtual headers and their native ABI declarations. */
#include "c_preprocess.h"
#include "c_virtual_decls.h"
#include "c_virtual_decls.inc"

#define EMIT_DECLS(block, text) cf_pp_emit_decls(CF_STR_LIT(text), &(block))

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
/* A Windows host only compiles for the Windows target, which never takes the
 * host layouts below. */
#ifndef _WIN32
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <inttypes.h>
#include <limits.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <semaphore.h>
#include <signal.h>
#include <spawn.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#ifdef __APPLE__
#include <sys/mount.h>
#endif
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#ifdef __linux__
#include <sys/ptrace.h>
#include <sys/syscall.h>
/* Linux's ptrace ABI, for C libraries older than parts of it: glibc 2.5
 * has none of the options and event codes, nor the register set requests.
 * glibc declares most of them as enumerators, which these macros match. */
#ifndef PTRACE_SETOPTIONS
#define PTRACE_SETOPTIONS 0x4200
#endif
#ifndef PTRACE_GETEVENTMSG
#define PTRACE_GETEVENTMSG 0x4201
#endif
#ifndef PTRACE_GETSIGINFO
#define PTRACE_GETSIGINFO 0x4202
#endif
#ifndef PTRACE_SETSIGINFO
#define PTRACE_SETSIGINFO 0x4203
#endif
#ifndef PTRACE_GETREGSET
#define PTRACE_GETREGSET 0x4204
#endif
#ifndef PTRACE_SETREGSET
#define PTRACE_SETREGSET 0x4205
#endif
#ifndef PTRACE_O_TRACESYSGOOD
#define PTRACE_O_TRACESYSGOOD 0x01
#endif
#ifndef PTRACE_O_TRACEFORK
#define PTRACE_O_TRACEFORK 0x02
#endif
#ifndef PTRACE_O_TRACEVFORK
#define PTRACE_O_TRACEVFORK 0x04
#endif
#ifndef PTRACE_O_TRACECLONE
#define PTRACE_O_TRACECLONE 0x08
#endif
#ifndef PTRACE_O_TRACEEXEC
#define PTRACE_O_TRACEEXEC 0x10
#endif
#ifndef PTRACE_O_TRACEVFORKDONE
#define PTRACE_O_TRACEVFORKDONE 0x20
#endif
#ifndef PTRACE_O_TRACEEXIT
#define PTRACE_O_TRACEEXIT 0x40
#endif
#ifndef PTRACE_EVENT_FORK
#define PTRACE_EVENT_FORK 1
#endif
#ifndef PTRACE_EVENT_VFORK
#define PTRACE_EVENT_VFORK 2
#endif
#ifndef PTRACE_EVENT_CLONE
#define PTRACE_EVENT_CLONE 3
#endif
#ifndef PTRACE_EVENT_EXEC
#define PTRACE_EVENT_EXEC 4
#endif
#ifndef PTRACE_EVENT_VFORK_DONE
#define PTRACE_EVENT_VFORK_DONE 5
#endif
#ifndef PTRACE_EVENT_EXIT
#define PTRACE_EVENT_EXIT 6
#endif
#if defined(__aarch64__) && defined(__has_include)
#if __has_include(<asm/ptrace.h>)
#include <asm/ptrace.h>
#define CF_HAS_ARM64_PTRACE 1
#endif
#endif
#endif
#endif

enum {
    VH_FLOAT = 17,
    VH_TERMIOS = 31, VH_RESOURCE, VH_SOCKET, VH_INET, VH_ARPA_INET, VH_UNIX, VH_IOCTL, VH_GRP,
    VH_NETDB, VH_NET_IF, VH_SIGSET, VH_POLL, VH_PTRACE, VH_UIO, VH_SHM, VH_XATTR, VH_MALLOC,
    VH_ATOMICS, VH_PTRAUTH, VH_ARM64_PTRACE, VH_SPAWN, VH_WIN_TIME_T, VH_MOUNT, VH_COUNT
};
static uint8_t  s_vhdr_seen[VH_COUNT]; /* prevent duplicate virtual header injection */

void cf_pp_reset_virtual_headers(void) {
    memset(s_vhdr_seen, 0, sizeof(s_vhdr_seen));
}

#define DEFINE_PRI(name) DEFINE_MACRO(#name, "\"" name "\"")
#define DEFINE_PRI_WIDTH(width) \
    DEFINE_PRI(PRId ## width); DEFINE_PRI(PRIi ## width); DEFINE_PRI(PRIo ## width); \
    DEFINE_PRI(PRIu ## width); DEFINE_PRI(PRIx ## width); DEFINE_PRI(PRIX ## width)

static void define_host_int(CfStr name, int value) {
    char text[24];
    snprintf(text, sizeof(text), "%d", value);
    cf_pp_define_macro(name, cf_str_cstr(text), NULL, -1, false, false);
}

/* DEFINE_MACRO takes sizeof(body), which is wrong when the body comes from a
 * ternary of two literals (sizeof is then a pointer).  Use strlen instead. */
static void define_text_macro(const char *name, const char *text) {
    cf_pp_define_macro(cf_str_cstr(name), cf_str_cstr(text), NULL, -1, false, false);
}

#define DEFINE_HOST_INT(name) define_host_int(CF_STR_LIT(#name), name)
#define STRINGIFY_HOST_BODY(...) #__VA_ARGS__
#define STRINGIFY_HOST(...) STRINGIFY_HOST_BODY(__VA_ARGS__)
#define DEFINE_WAIT_MACRO(name) \
    cf_pp_define_macro(CF_STR_LIT(#name), CF_STR_LIT(STRINGIFY_HOST(name(status))), \
                 (CfStr[]){CF_STR_LIT("status")}, 1, false, true)
#define DEFINE_TYPED_IOCTL(name, args) \
    cf_pp_define_macro(CF_STR_LIT(#name), CF_STR_LIT(STRINGIFY_HOST(name(type, number, payload))), \
                 args, 3, false, true)

#ifndef _WIN32
static void define_signal_handler(CfStr name, uintptr_t address) {
    char text[64];
    snprintf(text, sizeof(text), "((__cf_sighandler)0x%" PRIxPTR "ULL)", address);
    cf_pp_define_macro(name, cf_str_cstr(text), NULL, -1, false, false);
}

static void define_uint_macro(CfStr name, unsigned value) {
    char body[16];
    snprintf(body, sizeof(body), "%u", value);
    cf_pp_define_macro(name, cf_str_cstr(body), NULL, -1, false, false);
}

#define DEFINE_UINT_MACRO(name) define_uint_macro(CF_STR_LIT(#name), name)

typedef struct {
    const char *name;
    size_t off, size, align;
    const char *type;
    bool is_unsigned;
    size_t count;
} HostField;

#define HOST_ALIGN(type) offsetof(struct { char prefix; type value; }, value)
#define EMIT_HOST_OPAQUE(type) emit_host_opaque(#type, sizeof(type), HOST_ALIGN(type))

static void emit_host_opaque(const char *name, size_t size, size_t alignment) {
    char text[128];
    snprintf(text, sizeof(text),
             "typedef struct __attribute__((aligned(%zu))) { unsigned char __data[%zu]; } %s;\n",
             alignment, size, name);
    cf_pp_emit_str(text);
}

#define HOST_FIELD_SIZE(tag, member) sizeof(((struct tag *)0)->member)
#define HOST_FIELD(tag, member) \
    {#member, offsetof(struct tag, member), HOST_FIELD_SIZE(tag, member), \
     HOST_FIELD_SIZE(tag, member), NULL, ((struct tag){.member = -1}).member > 0, 0}
#define HOST_TYPED(tag, member, type) \
    {#member, offsetof(struct tag, member), HOST_FIELD_SIZE(tag, member), \
     HOST_ALIGN(type), #type, false, 0}
#define HOST_NESTED(tag, member, type) HOST_TYPED(tag, member, struct type)
#define HOST_ARRAY(tag, member, type) \
    {#member, offsetof(struct tag, member), HOST_FIELD_SIZE(tag, member), \
     HOST_ALIGN(type), #type, false, HOST_FIELD_SIZE(tag, member) / sizeof(type)}
#define EMIT_HOST_STRUCT(tag, fields) \
    emit_host_struct(#tag, fields, sizeof(fields) / sizeof((fields)[0]), \
                     sizeof(struct tag), HOST_ALIGN(struct tag))

static int compare_host_fields(const void *p, const void *q) {
    size_t a = ((const HostField *)p)->off, b = ((const HostField *)q)->off;
    return (a > b) - (a < b);
}

/* The libc headers select the ABI of the calls we make. Reconstruct that
 * layout with named fields and explicit gaps, including libc's reserved space. */
static void emit_host_struct(const char *tag, HostField *fields, size_t count,
                             size_t size, size_t alignment) {
    qsort(fields, count, sizeof(*fields), compare_host_fields);
    char text[96];
    snprintf(text, sizeof(text), "struct %s {\n", tag);
    cf_pp_emit_str(text);
    size_t end = 0, emitted_align = 1;
    for (size_t i = 0; i <= count; i++) {
        const HostField *f = i < count ? &fields[i] : NULL;
        size_t off = f ? f->off : size;
        if (off < end || (f && (off % f->align || (!f->type && f->size > 8))))
            cf_die(0, "cannot represent host struct %s layout", tag);
        if (off > end) {
            snprintf(text, sizeof(text), "unsigned char __cf_pad%zu[%zu];\n", i, off - end);
            cf_pp_emit_str(text);
        }
        if (!f) break;
        if (f->count) snprintf(text, sizeof(text), "%s %s[%zu];\n", f->type, f->name, f->count);
        else if (f->type) snprintf(text, sizeof(text), "%s %s;\n", f->type, f->name);
        else snprintf(text, sizeof(text), "%sint%zu_t %s;\n",
                      f->is_unsigned ? "u" : "", f->size * 8, f->name);
        cf_pp_emit_str(text);
        if (f->align > emitted_align) emitted_align = f->align;
        end = off + f->size;
    }
    if (emitted_align > alignment || size % alignment)
        cf_die(0, "cannot represent host struct %s alignment", tag);
    if (emitted_align < alignment) {
        snprintf(text, sizeof(text), "} __attribute__((aligned(%zu)));\n", alignment);
        cf_pp_emit_str(text);
    } else {
        EMIT_DECLS(vdecl_emit_host_opaque_types, "};\n");
    }
}

static void inject_timespec(void) {
    if (s_vhdr_seen[19]) return;
    s_vhdr_seen[19] = 1;
    HostField fields[] = { HOST_FIELD(timespec, tv_sec), HOST_FIELD(timespec, tv_nsec) };
    EMIT_HOST_STRUCT(timespec, fields);
}

static void inject_sys_types(void) {
    if (s_vhdr_seen[28]) return;
    s_vhdr_seen[28] = 1;
    char text[256];
    snprintf(text, sizeof(text),
             "typedef uint%zu_t uid_t;\ntypedef uint%zu_t gid_t;\ntypedef %sint%zu_t id_t;\n"
             "typedef %sint%zu_t dev_t;\ntypedef %sint%zu_t ino_t;\ntypedef %sint%zu_t nlink_t;\n",
             8 * sizeof(uid_t), 8 * sizeof(gid_t), (id_t)-1 > 0 ? "u" : "", 8 * sizeof(id_t),
             (dev_t)-1 > 0 ? "u" : "", 8 * sizeof(dev_t),
             (ino_t)-1 > 0 ? "u" : "", 8 * sizeof(ino_t),
             (nlink_t)-1 > 0 ? "u" : "", 8 * sizeof(nlink_t));
    cf_pp_emit_str(text);
    EMIT_DECLS(vdecl_sys_types_types, "typedef long ssize_t;\ntypedef long off_t;\ntypedef int pid_t;\n");
}

static void inject_termios(void) {
    if (s_vhdr_seen[VH_TERMIOS]) return;
    s_vhdr_seen[VH_TERMIOS] = 1;
    char text[128];
    snprintf(text, sizeof(text),
             "typedef uint%zu_t cc_t;\ntypedef uint%zu_t speed_t;\ntypedef uint%zu_t tcflag_t;\n",
             8 * sizeof(cc_t), 8 * sizeof(speed_t), 8 * sizeof(tcflag_t));
    cf_pp_emit_str(text);
    HostField fields[] = {
        HOST_TYPED(termios, c_iflag, tcflag_t), HOST_TYPED(termios, c_oflag, tcflag_t),
        HOST_TYPED(termios, c_cflag, tcflag_t), HOST_TYPED(termios, c_lflag, tcflag_t),
        HOST_ARRAY(termios, c_cc, cc_t),
    };
    EMIT_HOST_STRUCT(termios, fields);
    DEFINE_HOST_INT(NCCS);
    DEFINE_HOST_INT(IGNBRK);
    DEFINE_HOST_INT(BRKINT);
    DEFINE_HOST_INT(PARMRK);
    DEFINE_HOST_INT(ISTRIP);
    DEFINE_HOST_INT(INLCR);
    DEFINE_HOST_INT(IGNCR);
    DEFINE_HOST_INT(ICRNL);
    DEFINE_HOST_INT(IMAXBEL);
    DEFINE_HOST_INT(IXON);
    DEFINE_HOST_INT(IXOFF);
    DEFINE_HOST_INT(IXANY);
    DEFINE_HOST_INT(CSIZE);
    DEFINE_HOST_INT(CS8);
    DEFINE_HOST_INT(CLOCAL);
    DEFINE_HOST_INT(CREAD);
    DEFINE_HOST_INT(PARENB);
    DEFINE_HOST_INT(PARODD);
    DEFINE_HOST_INT(CSTOPB);
    DEFINE_HOST_INT(OPOST);
    DEFINE_HOST_INT(ECHO);
    DEFINE_HOST_INT(ECHONL);
    DEFINE_HOST_INT(ICANON);
    DEFINE_HOST_INT(ISIG);
    DEFINE_HOST_INT(IEXTEN);
    DEFINE_HOST_INT(VMIN);
    DEFINE_HOST_INT(VTIME);
    DEFINE_HOST_INT(TCSANOW);
    DEFINE_HOST_INT(TCSADRAIN);
    DEFINE_HOST_INT(TCSAFLUSH);
    DEFINE_HOST_INT(TCIFLUSH);
    DEFINE_HOST_INT(TCOFLUSH);
    DEFINE_HOST_INT(TCIOFLUSH);
    DEFINE_HOST_INT(B9600);
#ifdef CRTSCTS
    DEFINE_MACRO("CRTSCTS", STRINGIFY_HOST(CRTSCTS));
#endif
    EMIT_DECLS(vdecl_termios,
        "extern int tcgetattr(int, struct termios *);\n"
        "extern int tcsetattr(int, int, const struct termios *);\n"
        "extern int tcflush(int, int);\n"
        "extern int tcdrain(int);\n"
        "extern speed_t cfgetispeed(const struct termios *);\n"
        "extern speed_t cfgetospeed(const struct termios *);\n"
        "extern int cfsetispeed(struct termios *, speed_t);\n"
        "extern int cfsetospeed(struct termios *, speed_t);\n"
        "extern void cfmakeraw(struct termios *);\n"
    );
}

static void inject_sigset(void) {
    if (s_vhdr_seen[VH_SIGSET]) return;
    s_vhdr_seen[VH_SIGSET] = 1;
#ifdef __APPLE__
    EMIT_DECLS(vdecl_sigset_types, "typedef uint32_t sigset_t;\n");
#else
    EMIT_HOST_OPAQUE(sigset_t);
#endif
}

static void inject_siginfo(void) {
    inject_sys_types();
    EMIT_DECLS(vdecl_siginfo_types, "typedef struct __cf_siginfo siginfo_t;\n");
#define SIGINFO_FIELD(name, type) \
    {#name, offsetof(siginfo_t, name), sizeof(((siginfo_t *)0)->name), HOST_ALIGN(type), #type, false, 0}
    HostField fields[] = {
        SIGINFO_FIELD(si_signo, int), SIGINFO_FIELD(si_errno, int), SIGINFO_FIELD(si_code, int),
#ifdef __linux__
        {"", offsetof(siginfo_t, si_addr), sizeof(void *), HOST_ALIGN(void *),
         "union { void *si_addr; pid_t si_pid; }", false, 0},
#else
        SIGINFO_FIELD(si_addr, void *), SIGINFO_FIELD(si_pid, pid_t),
#endif
    };
#undef SIGINFO_FIELD
#ifdef __linux__
    if (offsetof(siginfo_t, si_addr) != offsetof(siginfo_t, si_pid))
        cf_die(0, "cannot represent host siginfo_t layout");
#endif
    emit_host_struct("__cf_siginfo", fields, sizeof(fields) / sizeof(fields[0]),
                     sizeof(siginfo_t), HOST_ALIGN(siginfo_t));
#ifdef TRAP_TRACE
    DEFINE_HOST_INT(TRAP_TRACE);
#endif
#ifdef TRAP_BRKPT
    DEFINE_HOST_INT(TRAP_BRKPT);
#endif
}

static void inject_sigaction(void) {
    EMIT_DECLS(vdecl_sigaction_types, "typedef void (*__cf_sigaction_handler)(int, siginfo_t *, void *);\n");
    HostField fields[] = {
        {"", offsetof(struct sigaction, sa_handler), sizeof(void (*)(int)), HOST_ALIGN(void *),
         "union { __cf_sighandler sa_handler; __cf_sigaction_handler sa_sigaction; }", false, 0},
        HOST_TYPED(sigaction, sa_mask, sigset_t), HOST_FIELD(sigaction, sa_flags),
    };
    if (offsetof(struct sigaction, sa_sigaction) != offsetof(struct sigaction, sa_handler))
        cf_die(0, "cannot represent host sigaction handlers");
    EMIT_HOST_STRUCT(sigaction, fields);
    DEFINE_HOST_INT(SA_RESTART);
    DEFINE_HOST_INT(SA_SIGINFO);
    EMIT_DECLS(vdecl_sigaction_types_2, "extern int sigaction(int, const struct sigaction *, struct sigaction *);\n");
}

#endif

/* ---- <ptrauth.h> ----------------------------------------------------------------
 * Clang's: the pointer authentication builtins where images sign pointers,
 * and elsewhere the same names as macros that check their arguments and
 * change nothing, so that one source builds for every target. */

typedef struct {
    CfStr name;
    CfStr body;
    int count;
    CfStr params[5];
} PtrauthMacro;

#define PTRAUTH_P(name) CF_STR_INIT(name)
#define PTRAUTH_VALUE_KEY_DATA { PTRAUTH_P("__value"), PTRAUTH_P("__key"), PTRAUTH_P("__data") }
#define PTRAUTH_RESIGN \
    { PTRAUTH_P("__value"), PTRAUTH_P("__old_key"), PTRAUTH_P("__old_data"), PTRAUTH_P("__new_key"), \
      PTRAUTH_P("__new_data") }
#define PTRAUTH_AUTH { PTRAUTH_P("__value"), PTRAUTH_P("__old_key"), PTRAUTH_P("__old_data") }

#ifdef CF_EMBED
static const PtrauthMacro s_ptrauth_intrinsics[] = {
    { CF_STR_INIT("ptrauth_strip"), CF_STR_INIT("__builtin_ptrauth_strip(__value, __key)"), 2,
      { PTRAUTH_P("__value"), PTRAUTH_P("__key") } },
    { CF_STR_INIT("ptrauth_blend_discriminator"),
      CF_STR_INIT("__builtin_ptrauth_blend_discriminator(__pointer, __integer)"), 2,
      { PTRAUTH_P("__pointer"), PTRAUTH_P("__integer") } },
    { CF_STR_INIT("ptrauth_sign_constant"), CF_STR_INIT("__builtin_ptrauth_sign_constant(__value, __key, __data)"), 3,
      PTRAUTH_VALUE_KEY_DATA },
    { CF_STR_INIT("ptrauth_sign_unauthenticated"),
      CF_STR_INIT("__builtin_ptrauth_sign_unauthenticated(__value, __key, __data)"), 3, PTRAUTH_VALUE_KEY_DATA },
    { CF_STR_INIT("ptrauth_auth_and_resign"),
      CF_STR_INIT("__builtin_ptrauth_auth_and_resign(__value, __old_key, __old_data, __new_key, __new_data)"), 5,
      PTRAUTH_RESIGN },
    { CF_STR_INIT("ptrauth_auth_function"),
      CF_STR_INIT("ptrauth_auth_and_resign(__value, __old_key, __old_data, ptrauth_key_function_pointer, 0)"), 3,
      PTRAUTH_AUTH },
    { CF_STR_INIT("ptrauth_auth_data"), CF_STR_INIT("__builtin_ptrauth_auth(__value, __old_key, __old_data)"), 3,
      PTRAUTH_AUTH },
    { CF_STR_INIT("ptrauth_string_discriminator"), CF_STR_INIT("__builtin_ptrauth_string_discriminator(__string)"), 1,
      { PTRAUTH_P("__string") } },
    { CF_STR_INIT("ptrauth_sign_generic_data"), CF_STR_INIT("__builtin_ptrauth_sign_generic_data(__value, __data)"), 2,
      { PTRAUTH_P("__value"), PTRAUTH_P("__data") } },
};
#endif

static const PtrauthMacro s_ptrauth_identities[] = {
    { CF_STR_INIT("ptrauth_strip"), CF_STR_INIT("({ (void)__key; __value; })"), 2,
      { PTRAUTH_P("__value"), PTRAUTH_P("__key") } },
    { CF_STR_INIT("ptrauth_blend_discriminator"),
      CF_STR_INIT("({ (void)__pointer; (void)__integer; ((ptrauth_extra_data_t)0); })"), 2,
      { PTRAUTH_P("__pointer"), PTRAUTH_P("__integer") } },
    { CF_STR_INIT("ptrauth_sign_constant"), CF_STR_INIT("({ (void)__key; (void)__data; __value; })"), 3,
      PTRAUTH_VALUE_KEY_DATA },
    { CF_STR_INIT("ptrauth_sign_unauthenticated"), CF_STR_INIT("({ (void)__key; (void)__data; __value; })"), 3,
      PTRAUTH_VALUE_KEY_DATA },
    { CF_STR_INIT("ptrauth_auth_and_resign"),
      CF_STR_INIT("({ (void)__old_key; (void)__old_data; (void)__new_key; (void)__new_data; __value; })"), 5,
      PTRAUTH_RESIGN },
    { CF_STR_INIT("ptrauth_auth_function"), CF_STR_INIT("({ (void)__old_key; (void)__old_data; __value; })"), 3,
      PTRAUTH_AUTH },
    { CF_STR_INIT("ptrauth_auth_data"), CF_STR_INIT("({ (void)__old_key; (void)__old_data; __value; })"), 3,
      PTRAUTH_AUTH },
    { CF_STR_INIT("ptrauth_string_discriminator"), CF_STR_INIT("({ (void)__string; ((ptrauth_extra_data_t)0); })"), 1,
      { PTRAUTH_P("__string") } },
    { CF_STR_INIT("ptrauth_sign_generic_data"),
      CF_STR_INIT("({ (void)__value; (void)__data; ((ptrauth_generic_signature_t)0); })"), 2,
      { PTRAUTH_P("__value"), PTRAUTH_P("__data") } },
    { CF_STR_INIT("ptrauth_type_discriminator"), CF_STR_INIT("((ptrauth_extra_data_t)0)"), 1,
      { PTRAUTH_P("__type") } },
};

/* The __ptrauth qualifiers of clang's ABI macros, which images without
 * pointer authentication drop. */
static const char *const s_ptrauth_qualifiers[] = {
    "__ptrauth_return_address", "__ptrauth_block_invocation_pointer", "__ptrauth_block_copy_helper",
    "__ptrauth_block_destroy_helper", "__ptrauth_block_byref_copy_helper", "__ptrauth_block_byref_destroy_helper",
    "__ptrauth_block_descriptor_pointer", "__ptrauth_objc_method_list_imp", "__ptrauth_objc_method_list_pointer",
    "__ptrauth_objc_isa_pointer", "__ptrauth_objc_isa_uintptr", "__ptrauth_objc_super_pointer",
    "__ptrauth_cxx_vtable_pointer", "__ptrauth_cxx_vtt_vtable_pointer", "__ptrauth_swift_heap_object_destructor",
    "__ptrauth_objc_sel", "__ptrauth_objc_sel_abi", "__ptrauth_objc_class_ro",
};

static const char *const s_ptrauth_keyed_qualifiers[] = {
    "__ptrauth_function_pointer", "__ptrauth_cxx_virtual_function_pointer", "__ptrauth_swift_function_pointer",
    "__ptrauth_swift_class_method_pointer", "__ptrauth_swift_protocol_witness_function_pointer",
    "__ptrauth_swift_value_witness_function_pointer",
};

static void define_ptrauth_macros(const PtrauthMacro *macros, size_t count) {
    for (size_t i = 0; i < count; i++)
        cf_pp_define_macro(macros[i].name, macros[i].body, macros[i].params, macros[i].count, false, true);
}

static void inject_ptrauth(void) {
    if (s_vhdr_seen[VH_PTRAUTH]) return;
    s_vhdr_seen[VH_PTRAUTH] = 1;
    EMIT_DECLS(vdecl_ptrauth_types,
        "typedef enum {\n"
        "    ptrauth_key_none = -1,\n"
        "    ptrauth_key_asia = 0,\n"
        "    ptrauth_key_asib = 1,\n"
        "    ptrauth_key_asda = 2,\n"
        "    ptrauth_key_asdb = 3,\n"
        "    ptrauth_key_process_independent_code = 0,\n"
        "    ptrauth_key_process_dependent_code = 1,\n"
        "    ptrauth_key_process_independent_data = 2,\n"
        "    ptrauth_key_process_dependent_data = 3,\n"
        "    ptrauth_key_return_address = 1,\n"
        "    ptrauth_key_frame_pointer = 3,\n"
        "    ptrauth_key_function_pointer = 0,\n"
        "    ptrauth_key_block_function = 0,\n"
        "    ptrauth_key_cxx_vtable_pointer = 2,\n"
        "    ptrauth_key_method_list_pointer = 2,\n"
        "    ptrauth_key_objc_isa_pointer = 2,\n"
        "    ptrauth_key_objc_super_pointer = 2,\n"
        "    ptrauth_key_objc_sel_pointer = 3,\n"
        "    ptrauth_key_objc_class_ro_pointer = 2,\n"
        "    ptrauth_key_block_descriptor_pointer = 2,\n"
        "    ptrauth_key_init_fini_pointer = 0\n"
        "} ptrauth_key;\n"
        "typedef size_t ptrauth_extra_data_t;\n"
        "typedef size_t ptrauth_generic_signature_t;\n"
    );
    static const CfStr type[] = { CF_STR_INIT("__type") };
    static const CfStr nop_cast[] = { CF_STR_INIT("__type"), CF_STR_INIT("__value") };
    cf_pp_define_macro(CF_STR_LIT("ptrauth_function_pointer_type_discriminator"),
                       CF_STR_LIT("((ptrauth_extra_data_t)0)"), type, 1, false, true);
    cf_pp_define_macro(CF_STR_LIT("ptrauth_nop_cast"), CF_STR_LIT("((__type)(__value))"), nop_cast, 2, false, true);
    DEFINE_MACRO("__ptrauth_objc_sel_discriminator", "0x57c2");
    DEFINE_MACRO("__ptrauth_objc_class_ro_discriminator", "0x61f8");
    DEFINE_MACRO("__ptrauth_init_fini_discriminator", "0xd9d4");
#ifdef CF_EMBED
    if (g_cf.target_arch == ARCH_ARM64 && cf_embed_arm64_ptrauth()) {
        define_ptrauth_macros(s_ptrauth_intrinsics, sizeof(s_ptrauth_intrinsics) / sizeof(s_ptrauth_intrinsics[0]));
        return;
    }
#endif
    define_ptrauth_macros(s_ptrauth_identities, sizeof(s_ptrauth_identities) / sizeof(s_ptrauth_identities[0]));
    for (size_t i = 0; i < sizeof(s_ptrauth_qualifiers) / sizeof(s_ptrauth_qualifiers[0]); i++)
        cf_pp_define_macro(cf_str_cstr(s_ptrauth_qualifiers[i]), CF_STR_LIT(""), NULL, -1, false, true);
    static const CfStr key[] = { CF_STR_INIT("__key") };
    for (size_t i = 0; i < sizeof(s_ptrauth_keyed_qualifiers) / sizeof(s_ptrauth_keyed_qualifiers[0]); i++)
        cf_pp_define_macro(cf_str_cstr(s_ptrauth_keyed_qualifiers[i]), CF_STR_LIT(""), key, 1, false, true);
}

static bool stdatomic_available(void) {
    return (g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_X64) && !(g_cf.cli_flags & CLI_VERILOG);
}

static void inject_stdatomic(void) {
    if (s_vhdr_seen[VH_ATOMICS]) return;
    s_vhdr_seen[VH_ATOMICS] = 1;
    EMIT_DECLS(vdecl_stdatomic_types,
        "typedef enum { memory_order_relaxed = 0, memory_order_consume = 1,\n"
        "    memory_order_acquire = 2, memory_order_release = 3,\n"
        "    memory_order_acq_rel = 4, memory_order_seq_cst = 5 } memory_order;\n"
        "typedef _Atomic(_Bool) atomic_bool;\n"
        "typedef _Atomic(char) atomic_char;\n"
        "typedef _Atomic(signed char) atomic_schar;\n"
        "typedef _Atomic(unsigned char) atomic_uchar;\n"
        "typedef _Atomic(short) atomic_short;\n"
        "typedef _Atomic(unsigned short) atomic_ushort;\n"
        "typedef _Atomic(int) atomic_int;\n"
        "typedef _Atomic(unsigned int) atomic_uint;\n"
        "typedef _Atomic(long) atomic_long;\n"
        "typedef _Atomic(unsigned long) atomic_ulong;\n"
        "typedef _Atomic(long long) atomic_llong;\n"
        "typedef _Atomic(unsigned long long) atomic_ullong;\n"
        "typedef _Atomic(size_t) atomic_size_t;\n"
        "typedef struct { unsigned char __value; } atomic_flag;\n"
    );
    DEFINE_MACRO("ATOMIC_FLAG_INIT", "{ 0 }");
    DEFINE_MACRO("ATOMIC_BOOL_LOCK_FREE", "2");
    DEFINE_MACRO("ATOMIC_CHAR_LOCK_FREE", "2");
    DEFINE_MACRO("ATOMIC_SHORT_LOCK_FREE", "2");
    DEFINE_MACRO("ATOMIC_INT_LOCK_FREE", "2");
    DEFINE_MACRO("ATOMIC_LONG_LOCK_FREE", "2");
    DEFINE_MACRO("ATOMIC_LLONG_LOCK_FREE", "2");
    DEFINE_MACRO("ATOMIC_POINTER_LOCK_FREE", "2");
#define ATOMIC_FUNCTION(name, body, ...) \
    cf_pp_define_macro(CF_STR_LIT(name), CF_STR_LIT(body), (CfStr[]){__VA_ARGS__}, \
                 sizeof((CfStr[]){__VA_ARGS__}) / sizeof(CfStr), false, true)
#define ATOMIC_BINARY(name, builtin) \
    ATOMIC_FUNCTION(#name "_explicit", #builtin "(o, v, m)", CF_STR_LIT("o"), CF_STR_LIT("v"), CF_STR_LIT("m")); \
    ATOMIC_FUNCTION(#name, #builtin "(o, v, memory_order_seq_cst)", CF_STR_LIT("o"), CF_STR_LIT("v"))
#define ATOMIC_COMPARE(name, weak) \
    ATOMIC_FUNCTION(#name "_explicit", "__atomic_compare_exchange_n(o, e, v, " #weak ", s, f)", \
                    CF_STR_LIT("o"), CF_STR_LIT("e"), CF_STR_LIT("v"), CF_STR_LIT("s"), CF_STR_LIT("f")); \
    ATOMIC_FUNCTION(#name, #name "_explicit(o, e, v, memory_order_seq_cst, memory_order_seq_cst)", \
                    CF_STR_LIT("o"), CF_STR_LIT("e"), CF_STR_LIT("v"))
    ATOMIC_FUNCTION("atomic_load_explicit", "__atomic_load_n(o, m)", CF_STR_LIT("o"), CF_STR_LIT("m"));
    ATOMIC_FUNCTION("atomic_load", "__atomic_load_n(o, memory_order_seq_cst)", CF_STR_LIT("o"));
    ATOMIC_FUNCTION("atomic_init", "__atomic_store_n(o, v, memory_order_relaxed)", CF_STR_LIT("o"), CF_STR_LIT("v"));
    ATOMIC_FUNCTION("ATOMIC_VAR_INIT", "(v)", CF_STR_LIT("v"));
    ATOMIC_BINARY(atomic_store, __atomic_store_n);
    ATOMIC_BINARY(atomic_exchange, __atomic_exchange_n);
    ATOMIC_BINARY(atomic_fetch_add, __cf_atomic_fetch_add);
    ATOMIC_BINARY(atomic_fetch_sub, __cf_atomic_fetch_sub);
    ATOMIC_BINARY(atomic_fetch_and, __atomic_fetch_and);
    ATOMIC_BINARY(atomic_fetch_or, __atomic_fetch_or);
    ATOMIC_BINARY(atomic_fetch_xor, __atomic_fetch_xor);
    ATOMIC_COMPARE(atomic_compare_exchange_strong, 0);
    ATOMIC_COMPARE(atomic_compare_exchange_weak, 1);
    ATOMIC_FUNCTION("atomic_flag_test_and_set_explicit", "__atomic_test_and_set(o, m)", CF_STR_LIT("o"), CF_STR_LIT("m"));
    ATOMIC_FUNCTION("atomic_flag_test_and_set", "__atomic_test_and_set(o, memory_order_seq_cst)", CF_STR_LIT("o"));
    ATOMIC_FUNCTION("atomic_flag_clear_explicit", "__atomic_clear(o, m)", CF_STR_LIT("o"), CF_STR_LIT("m"));
    ATOMIC_FUNCTION("atomic_flag_clear", "__atomic_clear(o, memory_order_seq_cst)", CF_STR_LIT("o"));
    ATOMIC_FUNCTION("atomic_thread_fence", "__atomic_thread_fence(m)", CF_STR_LIT("m"));
    ATOMIC_FUNCTION("atomic_signal_fence", "__atomic_signal_fence(m)", CF_STR_LIT("m"));
    ATOMIC_FUNCTION("atomic_is_lock_free", "__atomic_is_lock_free(sizeof(*(o)), (o))", CF_STR_LIT("o"));
    ATOMIC_FUNCTION("kill_dependency", "(y)", CF_STR_LIT("y"));
#undef ATOMIC_COMPARE
#undef ATOMIC_BINARY
#undef ATOMIC_FUNCTION
}

#ifndef _WIN32
#ifdef CF_HAS_ARM64_PTRACE
static void inject_arm64_ptrace(void) {
    if (s_vhdr_seen[VH_ARM64_PTRACE]) return;
    s_vhdr_seen[VH_ARM64_PTRACE] = 1;
    HostField regs[] = {
        HOST_ARRAY(user_pt_regs, regs, uint64_t), HOST_FIELD(user_pt_regs, sp),
        HOST_FIELD(user_pt_regs, pc), HOST_FIELD(user_pt_regs, pstate),
    };
    EMIT_HOST_STRUCT(user_pt_regs, regs);

    EMIT_DECLS(vdecl_arm64_ptrace_types, "struct __cf_hwdebug_reg { uint64_t addr; uint32_t ctrl; uint32_t pad; };\n");
    HostField hwdebug[] = {
        HOST_FIELD(user_hwdebug_state, dbg_info), HOST_FIELD(user_hwdebug_state, pad),
        {"dbg_regs", offsetof(struct user_hwdebug_state, dbg_regs),
         HOST_FIELD_SIZE(user_hwdebug_state, dbg_regs), HOST_ALIGN(uint64_t), "struct __cf_hwdebug_reg", false,
         HOST_FIELD_SIZE(user_hwdebug_state, dbg_regs) / HOST_FIELD_SIZE(user_hwdebug_state, dbg_regs[0])},
    };
    EMIT_HOST_STRUCT(user_hwdebug_state, hwdebug);

#ifdef SVE_PT_SIZE
    emit_host_opaque("__cf_fpsimd_reg", sizeof(__uint128_t), HOST_ALIGN(__uint128_t));
    HostField fpsimd[] = {
        {"vregs", offsetof(struct user_fpsimd_state, vregs), HOST_FIELD_SIZE(user_fpsimd_state, vregs),
         HOST_ALIGN(__uint128_t), "__cf_fpsimd_reg", false, HOST_FIELD_SIZE(user_fpsimd_state, vregs) / sizeof(__uint128_t)},
        HOST_FIELD(user_fpsimd_state, fpsr), HOST_FIELD(user_fpsimd_state, fpcr),
        HOST_ARRAY(user_fpsimd_state, __reserved, uint32_t),
    };
    EMIT_HOST_STRUCT(user_fpsimd_state, fpsimd);
    HostField sve[] = {
        HOST_FIELD(user_sve_header, size), HOST_FIELD(user_sve_header, max_size),
        HOST_FIELD(user_sve_header, vl), HOST_FIELD(user_sve_header, max_vl),
        HOST_FIELD(user_sve_header, flags), HOST_FIELD(user_sve_header, __reserved),
    };
    EMIT_HOST_STRUCT(user_sve_header, sve);
    EMIT_DECLS(vdecl_arm64_ptrace_types_2, "typedef uint32_t __u32;\n");
    DEFINE_HOST_INT(SVE_PT_REGS_MASK);
    DEFINE_HOST_INT(SVE_PT_REGS_FPSIMD);
    DEFINE_HOST_INT(SVE_PT_REGS_SVE);
    DEFINE_HOST_INT(SVE_PT_FPSIMD_OFFSET);
    cf_pp_define_macro(CF_STR_LIT("SVE_PT_SIZE"), CF_STR_LIT(STRINGIFY_HOST(SVE_PT_SIZE(vq, flags))),
                 (CfStr[]){CF_STR_LIT("vq"), CF_STR_LIT("flags")}, 2, false, true);
#endif
}
#endif

static void inject_select(void) {
    if (s_vhdr_seen[27]) return;
    s_vhdr_seen[27] = 1;
    fd_set probe;
    FD_ZERO(&probe);
    FD_SET(0, &probe);
    FD_SET(FD_SETSIZE - 1, &probe);
    const unsigned char *bytes = (const unsigned char *)&probe;
    if (FD_SETSIZE % 8 || FD_SETSIZE / 8 > sizeof(probe) ||
        bytes[0] != 1 || bytes[FD_SETSIZE / 8 - 1] != 128)
        cf_die(0, "cannot represent host fd_set bit order");

    EMIT_HOST_OPAQUE(fd_set);
    HostField fields[] = { HOST_FIELD(timeval, tv_sec), HOST_FIELD(timeval, tv_usec) };
    EMIT_HOST_STRUCT(timeval, fields);
    inject_timespec();
    inject_sigset();
    DEFINE_HOST_INT(FD_SETSIZE);
    CfStr args[] = {CF_STR_LIT("fd"), CF_STR_LIT("set")};
    cf_pp_define_macro(CF_STR_LIT("FD_SET"),
                 CF_STR_LIT("((void)((set)->__data[(fd) >> 3] |= 1U << ((fd) & 7)))"),
                 args, 2, false, true);
    cf_pp_define_macro(CF_STR_LIT("FD_CLR"),
                 CF_STR_LIT("((void)((set)->__data[(fd) >> 3] &= ~(1U << ((fd) & 7))))"),
                 args, 2, false, true);
    cf_pp_define_macro(CF_STR_LIT("FD_ISSET"),
                 CF_STR_LIT("(((set)->__data[(fd) >> 3] & (1U << ((fd) & 7))) != 0)"),
                 args, 2, false, true);
    cf_pp_define_macro(CF_STR_LIT("FD_ZERO"), CF_STR_LIT("((void)memset((set), 0, sizeof(fd_set)))"),
                 args + 1, 1, false, true);
    EMIT_DECLS(vdecl_select,
        "extern void *memset(void *, int, size_t);\n"
        "extern int select(int, fd_set *, fd_set *, fd_set *, struct timeval *);\n"
        "extern int pselect(int, fd_set *, fd_set *, fd_set *, const struct timespec *, const sigset_t *);\n"
    );
}

static void inject_socket(void) {
    if (s_vhdr_seen[VH_SOCKET]) return;
    s_vhdr_seen[VH_SOCKET] = 1;
    inject_sys_types();
    char text[96];
    snprintf(text, sizeof(text), "typedef %sint%zu_t socklen_t;\ntypedef uint%zu_t sa_family_t;\n",
             (socklen_t)-1 > 0 ? "u" : "", 8 * sizeof(socklen_t), 8 * sizeof(sa_family_t));
    cf_pp_emit_str(text);
    HostField address[] = {
#ifdef __APPLE__
        HOST_FIELD(sockaddr, sa_len),
#endif
        HOST_TYPED(sockaddr, sa_family, sa_family_t), HOST_ARRAY(sockaddr, sa_data, char),
    };
    EMIT_HOST_STRUCT(sockaddr, address);
    HostField linger[] = { HOST_FIELD(linger, l_onoff), HOST_FIELD(linger, l_linger) };
    EMIT_HOST_STRUCT(linger, linger);
    DEFINE_HOST_INT(AF_UNSPEC);
    DEFINE_HOST_INT(AF_UNIX);
    DEFINE_HOST_INT(AF_INET);
    DEFINE_HOST_INT(AF_INET6);
    DEFINE_HOST_INT(PF_UNIX);
#ifdef AF_CAN
    DEFINE_HOST_INT(AF_CAN);
    DEFINE_HOST_INT(PF_CAN);
#endif
    DEFINE_HOST_INT(SOCK_STREAM);
    DEFINE_HOST_INT(SOCK_DGRAM);
    DEFINE_HOST_INT(SOCK_RAW);
    DEFINE_HOST_INT(SOCK_SEQPACKET);
    DEFINE_HOST_INT(SOL_SOCKET);
    DEFINE_HOST_INT(SO_ERROR);
    DEFINE_HOST_INT(SO_LINGER);
    DEFINE_HOST_INT(SO_RCVTIMEO);
    DEFINE_HOST_INT(SO_REUSEADDR);
    DEFINE_HOST_INT(SO_SNDBUF);
    DEFINE_HOST_INT(SHUT_RD);
    DEFINE_HOST_INT(SHUT_WR);
    DEFINE_HOST_INT(SHUT_RDWR);
    DEFINE_HOST_INT(MSG_PEEK);
    DEFINE_HOST_INT(MSG_DONTWAIT);
#ifdef MSG_NOSIGNAL
    DEFINE_HOST_INT(MSG_NOSIGNAL);
#endif
    EMIT_DECLS(vdecl_socket,
        "extern int socket(int, int, int);\n"
        "extern int socketpair(int, int, int, int *);\n"
        "extern int bind(int, const struct sockaddr *, socklen_t);\n"
        "extern int connect(int, const struct sockaddr *, socklen_t);\n"
        "extern int listen(int, int);\n"
        "extern int accept(int, struct sockaddr *, socklen_t *);\n"
        "extern int getsockname(int, struct sockaddr *, socklen_t *);\n"
        "extern int getpeername(int, struct sockaddr *, socklen_t *);\n"
        "extern int getsockopt(int, int, int, void *, socklen_t *);\n"
        "extern int setsockopt(int, int, int, const void *, socklen_t);\n"
        "extern int shutdown(int, int);\n"
        "extern ssize_t send(int, const void *, size_t, int);\n"
        "extern ssize_t recv(int, void *, size_t, int);\n"
        "extern ssize_t sendto(int, const void *, size_t, int, const struct sockaddr *, socklen_t);\n"
        "extern ssize_t recvfrom(int, void *, size_t, int, struct sockaddr *, socklen_t *);\n"
    );
}

static void inject_inet(void) {
    if (s_vhdr_seen[VH_INET]) return;
    s_vhdr_seen[VH_INET] = 1;
    inject_socket();
    EMIT_DECLS(vdecl_inet_types, "typedef uint16_t in_port_t;\ntypedef uint32_t in_addr_t;\n");
    HostField address[] = { HOST_TYPED(in_addr, s_addr, in_addr_t) };
    EMIT_HOST_STRUCT(in_addr, address);
    HostField endpoint[] = {
#ifdef __APPLE__
        HOST_FIELD(sockaddr_in, sin_len),
#endif
        HOST_TYPED(sockaddr_in, sin_family, sa_family_t),
        HOST_TYPED(sockaddr_in, sin_port, in_port_t), HOST_NESTED(sockaddr_in, sin_addr, in_addr),
    };
    EMIT_HOST_STRUCT(sockaddr_in, endpoint);
    DEFINE_HOST_INT(IPPROTO_IP);
    DEFINE_HOST_INT(IPPROTO_TCP);
    DEFINE_HOST_INT(IPPROTO_UDP);
    DEFINE_HOST_INT(IPPROTO_IPV6);
    DEFINE_MACRO("INADDR_ANY", STRINGIFY_HOST(INADDR_ANY));
    DEFINE_MACRO("INADDR_LOOPBACK", STRINGIFY_HOST(INADDR_LOOPBACK));
    DEFINE_MACRO("INADDR_BROADCAST", STRINGIFY_HOST(INADDR_BROADCAST));
    DEFINE_MACRO("INADDR_NONE", STRINGIFY_HOST(INADDR_NONE));
    EMIT_DECLS(vdecl_inet,
        "extern uint32_t htonl(uint32_t);\n"
        "extern uint16_t htons(uint16_t);\n"
        "extern uint32_t ntohl(uint32_t);\n"
        "extern uint16_t ntohs(uint16_t);\n"
    );
}

static void inject_tm(void) {
    HostField fields[] = {
        HOST_FIELD(tm, tm_sec), HOST_FIELD(tm, tm_min), HOST_FIELD(tm, tm_hour),
        HOST_FIELD(tm, tm_mday), HOST_FIELD(tm, tm_mon), HOST_FIELD(tm, tm_year),
        HOST_FIELD(tm, tm_wday), HOST_FIELD(tm, tm_yday), HOST_FIELD(tm, tm_isdst),
        HOST_FIELD(tm, tm_gmtoff), HOST_TYPED(tm, tm_zone, const char *),
    };
    EMIT_HOST_STRUCT(tm, fields);
}

static void inject_stat(void) {
    inject_timespec();
    HostField fields[] = {
        HOST_FIELD(stat, st_dev), HOST_FIELD(stat, st_ino), HOST_FIELD(stat, st_mode),
        HOST_FIELD(stat, st_nlink), HOST_FIELD(stat, st_uid), HOST_FIELD(stat, st_gid),
        HOST_FIELD(stat, st_rdev), HOST_FIELD(stat, st_size), HOST_FIELD(stat, st_blocks),
        HOST_FIELD(stat, st_blksize),
#ifdef __APPLE__
        HOST_NESTED(stat, st_atimespec, timespec), HOST_NESTED(stat, st_mtimespec, timespec),
        HOST_NESTED(stat, st_ctimespec, timespec), HOST_NESTED(stat, st_birthtimespec, timespec),
        HOST_FIELD(stat, st_flags), HOST_FIELD(stat, st_gen), HOST_FIELD(stat, st_lspare),
        HOST_ARRAY(stat, st_qspare, int64_t),
#else
        HOST_NESTED(stat, st_atim, timespec), HOST_NESTED(stat, st_mtim, timespec),
        HOST_NESTED(stat, st_ctim, timespec),
#endif
    };
    EMIT_HOST_STRUCT(stat, fields);
#ifdef __APPLE__
    DEFINE_MACRO("st_atim", "st_atimespec");
    DEFINE_MACRO("st_mtim", "st_mtimespec");
    DEFINE_MACRO("st_ctim", "st_ctimespec");
#endif
    DEFINE_MACRO("st_atime", "st_atim.tv_sec");
    DEFINE_MACRO("st_mtime", "st_mtim.tv_sec");
    DEFINE_MACRO("st_ctime", "st_ctim.tv_sec");
    DEFINE_UINT_MACRO(S_IFMT);
    DEFINE_UINT_MACRO(S_IFREG);
    DEFINE_UINT_MACRO(S_IFDIR);
    DEFINE_UINT_MACRO(S_IFCHR);
    DEFINE_UINT_MACRO(S_IFBLK);
    DEFINE_UINT_MACRO(S_IFIFO);
    DEFINE_UINT_MACRO(S_IFLNK);
    DEFINE_UINT_MACRO(S_IFSOCK);
    DEFINE_UINT_MACRO(S_IRUSR);
    DEFINE_UINT_MACRO(S_IWUSR);
    DEFINE_UINT_MACRO(S_IXUSR);
    DEFINE_UINT_MACRO(S_IRWXU);
    DEFINE_UINT_MACRO(S_IRGRP);
    DEFINE_UINT_MACRO(S_IWGRP);
    DEFINE_UINT_MACRO(S_IXGRP);
    DEFINE_UINT_MACRO(S_IRWXG);
    DEFINE_UINT_MACRO(S_IROTH);
    DEFINE_UINT_MACRO(S_IWOTH);
    DEFINE_UINT_MACRO(S_IXOTH);
    DEFINE_UINT_MACRO(S_IRWXO);
    DEFINE_UINT_MACRO(S_ISUID);
    DEFINE_UINT_MACRO(S_ISGID);
    DEFINE_UINT_MACRO(S_ISVTX);
    const CfStr mode = CF_STR_LIT("m");
#define DEFINE_MODE_TEST(name, kind) \
    cf_pp_define_macro(CF_STR_LIT(#name), CF_STR_LIT("(((m) & S_IFMT) == " #kind ")"), &mode, 1, false, true)
    DEFINE_MODE_TEST(S_ISREG, S_IFREG);
    DEFINE_MODE_TEST(S_ISDIR, S_IFDIR);
    DEFINE_MODE_TEST(S_ISCHR, S_IFCHR);
    DEFINE_MODE_TEST(S_ISBLK, S_IFBLK);
    DEFINE_MODE_TEST(S_ISFIFO, S_IFIFO);
    DEFINE_MODE_TEST(S_ISLNK, S_IFLNK);
    DEFINE_MODE_TEST(S_ISSOCK, S_IFSOCK);
#undef DEFINE_MODE_TEST
}

static void inject_dirent(void) {
    HostField fields[] = {
        HOST_FIELD(dirent, d_ino), HOST_ARRAY(dirent, d_name, char),
#if defined(__APPLE__)
        HOST_FIELD(dirent, d_namlen),
#if __DARWIN_64_BIT_INO_T
        HOST_FIELD(dirent, d_seekoff),
#endif
#elif defined(_DIRENT_HAVE_D_OFF)
        HOST_FIELD(dirent, d_off),
#endif
#if defined(__APPLE__) || defined(_DIRENT_HAVE_D_RECLEN)
        HOST_FIELD(dirent, d_reclen),
#endif
#if defined(__APPLE__) || defined(_DIRENT_HAVE_D_TYPE)
        HOST_FIELD(dirent, d_type),
#endif
    };
    EMIT_HOST_STRUCT(dirent, fields);
    EMIT_DECLS(vdecl_dirent_types,
        "typedef struct __cf_dir DIR;\n"
        "extern DIR *opendir(const char *);\n"
        "extern struct dirent *readdir(DIR *);\n"
        "extern int closedir(DIR *);\n"
    );
}

#endif

static void define_char_limits(void) {
    if (cf_char_is_unsigned()) {
        DEFINE_MACRO("CHAR_MIN", "0");
        DEFINE_MACRO("CHAR_MAX", "255");
    } else {
        DEFINE_MACRO("CHAR_MIN", "(-128)");
        DEFINE_MACRO("CHAR_MAX", "127");
    }
}

/* POSIX targets: wchar_t and wint_t are 32 bits. */
static void define_wide_limits(void) {
    if (cf_wchar_is_unsigned()) {
        DEFINE_MACRO("WCHAR_MIN", "0U");
        DEFINE_MACRO("WCHAR_MAX", "4294967295U");
    } else {
        DEFINE_MACRO("WCHAR_MIN", "(-2147483647 - 1)");
        DEFINE_MACRO("WCHAR_MAX", "2147483647");
    }
    if (cf_wint_is_unsigned()) {
        DEFINE_MACRO("WINT_MIN", "0U");
        DEFINE_MACRO("WINT_MAX", "4294967295U");
    } else {
        DEFINE_MACRO("WINT_MIN", "(-2147483647 - 1)");
        DEFINE_MACRO("WINT_MAX", "2147483647");
    }
}

static void inject_integer_literals(void) {
    const CfStr value = CF_STR_LIT("n");
#define DEFINE_LITERAL(name, suffix) \
    cf_pp_define_macro(CF_STR_LIT(name), CF_STR_LIT("n" suffix), &value, 1, false, true)
    DEFINE_LITERAL("INT8_C", "");
    DEFINE_LITERAL("UINT8_C", "");
    DEFINE_LITERAL("INT16_C", "");
    DEFINE_LITERAL("UINT16_C", "");
    DEFINE_LITERAL("INT32_C", "");
    DEFINE_LITERAL("UINT32_C", " ## U");
    DEFINE_LITERAL("INT64_C", " ## L");
    DEFINE_LITERAL("UINT64_C", " ## UL");
    DEFINE_LITERAL("INTMAX_C", " ## L");
    DEFINE_LITERAL("UINTMAX_C", " ## UL");
#undef DEFINE_LITERAL
}

/* Windows x64 hosted header surface.  CFabric cross-compiles this target from
 * macOS or Linux, where the real UCRT headers and their layouts are not
 * available.  These declarations describe the stable x64 UCRT ABI: LLP64
 * types, 64-bit time_t, the _stat64 layout, and the accessor macros for the
 * CRT's stdio streams and errno.  Only the standard hosted subset is here;
 * POSIX headers are rejected explicitly instead of injecting a host layout. */
static bool cf_pp_inject_windows_header(CfStr hdr) {
    if (cf_str_eq(hdr, CF_STR_LIT("ptrauth.h"))) {
        inject_ptrauth();
        return true;
    }
    if (cf_str_eq(hdr, CF_STR_LIT("stdatomic.h"))) {
        if (!stdatomic_available()) return false;
        inject_stdatomic();
        return true;
    }
    if (cf_str_eq(hdr, CF_STR_LIT("assert.h"))) {
        const CfStr expr = CF_STR_LIT("condition");
        if (cf_pp_macro_defined(CF_STR_LIT("NDEBUG"))) {
            cf_pp_define_macro(CF_STR_LIT("assert"), CF_STR_LIT("((void)0)"), &expr, 1, false, true);
        } else {
            cf_pp_inject_virtual_header(CF_STR_LIT("stdio.h"));
            cf_pp_inject_virtual_header(CF_STR_LIT("stdlib.h"));
            cf_pp_define_macro(CF_STR_LIT("assert"),
                CF_STR_LIT("((void)((condition) || (fprintf(stderr, "
                           "\"%s:%d: %s: Assertion '%s' failed.\\n\", "
                           "__FILE__, __LINE__, __func__, #condition), abort(), 0)))"),
                &expr, 1, false, true);
        }
        DEFINE_MACRO("static_assert", "_Static_assert");
        return true;
    }
    if (cf_str_eq(hdr, CF_STR_LIT("stdint.h")) || cf_str_eq(hdr, CF_STR_LIT("stddef.h")) ||
        cf_str_eq(hdr, CF_STR_LIT("stdbool.h")) || cf_str_eq(hdr, CF_STR_LIT("limits.h"))) {
        if (!s_vhdr_seen[0]) {
            s_vhdr_seen[0] = 1;
            DEFINE_MACRO("NULL", "((void *)0)");
            DEFINE_MACRO("offsetof", "__builtin_offsetof");
            DEFINE_MACRO("INT8_MIN",   "(-128)");
            DEFINE_MACRO("INT8_MAX",   "127");
            DEFINE_MACRO("UINT8_MAX",  "255");
            DEFINE_MACRO("INT16_MIN",  "(-32768)");
            DEFINE_MACRO("INT16_MAX",  "32767");
            DEFINE_MACRO("UINT16_MAX", "65535");
            DEFINE_MACRO("INT32_MIN",  "(-2147483647 - 1)");
            DEFINE_MACRO("INT32_MAX",  "2147483647");
            DEFINE_MACRO("UINT32_MAX", "4294967295U");
            DEFINE_MACRO("INT64_MIN",  "(-9223372036854775807LL - 1)");
            DEFINE_MACRO("INT64_MAX",  "9223372036854775807LL");
            DEFINE_MACRO("UINT64_MAX", "18446744073709551615ULL");
            DEFINE_MACRO("INTPTR_MIN", "INT64_MIN");
            DEFINE_MACRO("INTPTR_MAX", "INT64_MAX");
            DEFINE_MACRO("UINTPTR_MAX", "UINT64_MAX");
            DEFINE_MACRO("INTMAX_MIN", "INT64_MIN");
            DEFINE_MACRO("INTMAX_MAX", "INT64_MAX");
            DEFINE_MACRO("UINTMAX_MAX", "UINT64_MAX");
            DEFINE_MACRO("INT_MAX",    "2147483647");
            DEFINE_MACRO("INT_MIN",    "(-2147483647 - 1)");
            DEFINE_MACRO("UINT_MAX",   "4294967295U");
            DEFINE_MACRO("CHAR_BIT",   "8");
            define_char_limits();
            DEFINE_MACRO("SCHAR_MIN",  "(-128)");
            DEFINE_MACRO("SCHAR_MAX",  "127");
            DEFINE_MACRO("UCHAR_MAX",  "255");
            DEFINE_MACRO("SHRT_MIN",   "(-32768)");
            DEFINE_MACRO("SHRT_MAX",   "32767");
            DEFINE_MACRO("USHRT_MAX",  "65535");
            /* LLP64: long is 32 bits. */
            DEFINE_MACRO("LONG_MIN",   "(-2147483647L - 1)");
            DEFINE_MACRO("LONG_MAX",   "2147483647L");
            DEFINE_MACRO("ULONG_MAX",  "4294967295UL");
            DEFINE_MACRO("SIZE_MAX",   "18446744073709551615ULL");
            DEFINE_MACRO("PTRDIFF_MIN", "(-9223372036854775807LL - 1)");
            DEFINE_MACRO("PTRDIFF_MAX", "9223372036854775807LL");
            DEFINE_MACRO("WCHAR_MIN", "0");
            DEFINE_MACRO("WCHAR_MAX", "65535");
            DEFINE_MACRO("WINT_MIN",  "0");
            DEFINE_MACRO("WINT_MAX",  "65535");
            cf_pp_emit_str("typedef long long intmax_t;\n"
                           "typedef unsigned long long uintmax_t;\n");
            const CfStr value = CF_STR_LIT("n");
            cf_pp_define_macro(CF_STR_LIT("INT8_C"), CF_STR_LIT("n"), &value, 1, false, true);
            cf_pp_define_macro(CF_STR_LIT("UINT8_C"), CF_STR_LIT("n"), &value, 1, false, true);
            cf_pp_define_macro(CF_STR_LIT("INT16_C"), CF_STR_LIT("n"), &value, 1, false, true);
            cf_pp_define_macro(CF_STR_LIT("UINT16_C"), CF_STR_LIT("n"), &value, 1, false, true);
            cf_pp_define_macro(CF_STR_LIT("INT32_C"), CF_STR_LIT("n"), &value, 1, false, true);
            cf_pp_define_macro(CF_STR_LIT("UINT32_C"), CF_STR_LIT("n ## U"), &value, 1, false, true);
            cf_pp_define_macro(CF_STR_LIT("INT64_C"), CF_STR_LIT("n ## LL"), &value, 1, false, true);
            cf_pp_define_macro(CF_STR_LIT("UINT64_C"), CF_STR_LIT("n ## ULL"), &value, 1, false, true);
            cf_pp_define_macro(CF_STR_LIT("INTMAX_C"), CF_STR_LIT("n ## LL"), &value, 1, false, true);
            cf_pp_define_macro(CF_STR_LIT("UINTMAX_C"), CF_STR_LIT("n ## ULL"), &value, 1, false, true);
        }
        return true;
    }
    if (cf_str_eq(hdr, CF_STR_LIT("inttypes.h"))) {
        if (!s_vhdr_seen[21]) {
            s_vhdr_seen[21] = 1;
            DEFINE_MACRO("PRId8", "\"d\"");   DEFINE_MACRO("PRIi8", "\"i\"");
            DEFINE_MACRO("PRIu8", "\"u\"");   DEFINE_MACRO("PRIx8", "\"x\"");
            DEFINE_MACRO("PRIX8", "\"X\"");   DEFINE_MACRO("PRId16", "\"d\"");
            DEFINE_MACRO("PRIi16", "\"i\"");  DEFINE_MACRO("PRIu16", "\"u\"");
            DEFINE_MACRO("PRIx16", "\"x\"");  DEFINE_MACRO("PRIX16", "\"X\"");
            DEFINE_MACRO("PRId32", "\"d\"");  DEFINE_MACRO("PRIi32", "\"i\"");
            DEFINE_MACRO("PRIu32", "\"u\"");  DEFINE_MACRO("PRIx32", "\"x\"");
            DEFINE_MACRO("PRIX32", "\"X\"");  DEFINE_MACRO("PRId64", "\"lld\"");
            DEFINE_MACRO("PRIi64", "\"lli\""); DEFINE_MACRO("PRIu64", "\"llu\"");
            DEFINE_MACRO("PRIx64", "\"llx\""); DEFINE_MACRO("PRIX64", "\"llX\"");
            DEFINE_MACRO("PRIdPTR", "\"lld\""); DEFINE_MACRO("PRIuPTR", "\"llu\"");
            DEFINE_MACRO("PRIxPTR", "\"llx\""); DEFINE_MACRO("PRIdMAX", "\"lld\"");
            DEFINE_MACRO("PRIuMAX", "\"llu\""); DEFINE_MACRO("PRIxMAX", "\"llx\"");
        }
        return true;
    }
    if (cf_str_eq(hdr, CF_STR_LIT("stdio.h"))) {
        if (!s_vhdr_seen[2]) {
            s_vhdr_seen[2] = 1;
            DEFINE_MACRO("EOF", "(-1)");
            DEFINE_MACRO("BUFSIZ", "512");
            DEFINE_MACRO("_IOFBF", "0");
            DEFINE_MACRO("_IOLBF", "64");
            DEFINE_MACRO("_IONBF", "4");
            DEFINE_MACRO("FILENAME_MAX", "260");
            DEFINE_MACRO("SEEK_SET", "0");
            DEFINE_MACRO("SEEK_CUR", "1");
            DEFINE_MACRO("SEEK_END", "2");
            DEFINE_MACRO("stdin",  "(__acrt_iob_func(0))");
            DEFINE_MACRO("stdout", "(__acrt_iob_func(1))");
            DEFINE_MACRO("stderr", "(__acrt_iob_func(2))");
            cf_pp_emit_str(
                "typedef void FILE;\n"
                "extern FILE *__acrt_iob_func(unsigned);\n"
                "extern int printf(const char *, ...);\n"
                "extern int fprintf(FILE *, const char *, ...);\n"
                "extern int snprintf(char *, size_t, const char *, ...);\n"
                "extern int sprintf(char *, const char *, ...);\n"
                "extern int vsnprintf(char *, size_t, const char *, __builtin_va_list);\n"
                "extern int vfprintf(FILE *, const char *, __builtin_va_list);\n"
                "extern int vprintf(const char *, __builtin_va_list);\n"
                "extern int puts(const char *);\n"
                "extern int fputs(const char *, FILE *);\n"
                "extern int putchar(int);\n"
                "extern int getchar(void);\n"
                "extern int fputc(int, FILE *);\n"
                "extern int fgetc(FILE *);\n"
                "extern int getc(FILE *);\n"
                "extern void rewind(FILE *);\n"
                "extern char *fgets(char *, int, FILE *);\n"
                "extern int fileno(FILE *);\n"
                "extern int feof(FILE *);\n"
                "extern int ferror(FILE *);\n"
                "extern void clearerr(FILE *);\n"
                "extern int ungetc(int, FILE *);\n"
                "extern FILE *fopen(const char *, const char *);\n"
                "extern FILE *freopen(const char *, const char *, FILE *);\n"
                "extern size_t fread(void *, size_t, size_t, FILE *);\n"
                "extern size_t fwrite(const void *, size_t, size_t, FILE *);\n"
                "extern int fclose(FILE *);\n"
                "extern int fflush(FILE *);\n"
                "extern int setvbuf(FILE *, char *, int, size_t);\n"
                "extern int fseek(FILE *, long, int);\n"
                "extern long ftell(FILE *);\n"
                "extern int remove(const char *);\n"
                "extern int rename(const char *, const char *);\n"
                "extern void perror(const char *);\n"
                "extern int sscanf(const char *, const char *, ...);\n"
                "extern int fscanf(FILE *, const char *, ...);\n"
                "extern FILE *tmpfile(void);\n"
                "extern char *tmpnam(char *);\n");
        }
        return true;
    }
    if (cf_str_eq(hdr, CF_STR_LIT("stdlib.h"))) {
        if (!s_vhdr_seen[3]) {
            s_vhdr_seen[3] = 1;
            DEFINE_MACRO("EXIT_SUCCESS", "0");
            DEFINE_MACRO("EXIT_FAILURE", "1");
            DEFINE_MACRO("RAND_MAX", "32767");
            DEFINE_MACRO("alloca", "__builtin_alloca");
            cf_pp_emit_str(
                "extern void *malloc(size_t);\n"
                "extern void *calloc(size_t, size_t);\n"
                "extern void *realloc(void *, size_t);\n"
                "extern void free(void *);\n"
                "extern char *getenv(const char *);\n"
                "extern int system(const char *);\n"
                "extern int atoi(const char *);\n"
                "extern long atol(const char *);\n"
                "extern long long atoll(const char *);\n"
                "extern double atof(const char *);\n"
                "extern long strtol(const char *, char **, int);\n"
                "extern unsigned long strtoul(const char *, char **, int);\n"
                "extern long long strtoll(const char *, char **, int);\n"
                "extern unsigned long long strtoull(const char *, char **, int);\n"
                "extern float strtof(const char *, char **);\n"
                "extern double strtod(const char *, char **);\n"
                "extern void exit(int);\n"
                "extern void _exit(int);\n"
                "extern int atexit(void (*)(void));\n"
                "extern void abort(void);\n"
                "extern int rand(void);\n"
                "extern void srand(unsigned int);\n"
                "extern int abs(int);\n"
                "extern long labs(long);\n"
                "extern long long llabs(long long);\n"
                "extern void qsort(void *, size_t, size_t, int (*)(const void *, const void *));\n"
                "extern void *bsearch(const void *, const void *, size_t, size_t, int (*)(const void *, const void *));\n");
        }
        return true;
    }
    if (cf_str_eq(hdr, CF_STR_LIT("string.h"))) {
        if (!s_vhdr_seen[4]) {
            s_vhdr_seen[4] = 1;
            DEFINE_MACRO("strdup", "_strdup");
            DEFINE_MACRO("strcasecmp", "_stricmp");
            DEFINE_MACRO("strncasecmp", "_strnicmp");
            cf_pp_emit_str(
                "extern void *memcpy(void *, const void *, size_t);\n"
                "extern void *memmove(void *, const void *, size_t);\n"
                "extern void *memset(void *, int, size_t);\n"
                "extern int memcmp(const void *, const void *, size_t);\n"
                "extern void *memchr(const void *, int, size_t);\n"
                "extern size_t strlen(const char *);\n"
                "extern int strcmp(const char *, const char *);\n"
                "extern int strncmp(const char *, const char *, size_t);\n"
                "extern char *strcpy(char *, const char *);\n"
                "extern char *strncpy(char *, const char *, size_t);\n"
                "extern char *strcat(char *, const char *);\n"
                "extern char *strncat(char *, const char *, size_t);\n"
                "extern char *strchr(const char *, int);\n"
                "extern char *strrchr(const char *, int);\n"
                "extern char *strstr(const char *, const char *);\n"
                "extern size_t strcspn(const char *, const char *);\n"
                "extern size_t strspn(const char *, const char *);\n"
                "extern char *strpbrk(const char *, const char *);\n"
                "extern size_t strnlen(const char *, size_t);\n"
                "extern char *strerror(int);\n"
                "extern char *_strdup(const char *);\n"
                "extern int _stricmp(const char *, const char *);\n"
                "extern int _strnicmp(const char *, const char *, size_t);\n");
        }
        return true;
    }
    if (cf_str_eq(hdr, CF_STR_LIT("errno.h"))) {
        if (!s_vhdr_seen[7]) {
            s_vhdr_seen[7] = 1;
            DEFINE_MACRO("errno", "(*_errno())");
            DEFINE_MACRO("EPERM", "1");
            DEFINE_MACRO("ENOENT", "2");
            DEFINE_MACRO("EINTR", "4");
            DEFINE_MACRO("EIO", "5");
            DEFINE_MACRO("EBADF", "9");
            DEFINE_MACRO("EAGAIN", "11");
            DEFINE_MACRO("ENOMEM", "12");
            DEFINE_MACRO("EACCES", "13");
            DEFINE_MACRO("EEXIST", "17");
            DEFINE_MACRO("ENOTDIR", "20");
            DEFINE_MACRO("EISDIR", "21");
            DEFINE_MACRO("EINVAL", "22");
            DEFINE_MACRO("ENOSPC", "28");
            DEFINE_MACRO("ERANGE", "34");
            DEFINE_MACRO("EDOM", "33");
            DEFINE_MACRO("EILSEQ", "42");
            DEFINE_MACRO("ENOSYS", "40");
            cf_pp_emit_str("extern int *_errno(void);\n");
        }
        return true;
    }
    if (cf_str_eq(hdr, CF_STR_LIT("ctype.h"))) {
        if (!s_vhdr_seen[6]) {
            s_vhdr_seen[6] = 1;
            cf_pp_emit_str(
                "extern int isalnum(int);\n"
                "extern int isalpha(int);\n"
                "extern int isascii(int);\n"
                "extern int iscntrl(int);\n"
                "extern int isdigit(int);\n"
                "extern int isgraph(int);\n"
                "extern int islower(int);\n"
                "extern int isprint(int);\n"
                "extern int ispunct(int);\n"
                "extern int isspace(int);\n"
                "extern int isupper(int);\n"
                "extern int isxdigit(int);\n"
                "extern int tolower(int);\n"
                "extern int toupper(int);\n");
        }
        return true;
    }
    if (cf_str_eq(hdr, CF_STR_LIT("time.h"))) {
        if (!s_vhdr_seen[5]) {
            s_vhdr_seen[5] = 1;
            DEFINE_MACRO("CLOCKS_PER_SEC", "1000");
            DEFINE_MACRO("CLOCK_REALTIME", "0");
            DEFINE_MACRO("CLOCK_MONOTONIC", "1");
            DEFINE_MACRO("TIME_UTC", "1");
            if (!s_vhdr_seen[VH_WIN_TIME_T]) {
                s_vhdr_seen[VH_WIN_TIME_T] = 1;
                cf_pp_emit_str("typedef long long time_t;\n");
            }
            cf_pp_emit_str(
                "typedef long clock_t;\n"
                "struct timespec { time_t tv_sec; long tv_nsec; };\n"
                "struct tm { int tm_sec; int tm_min; int tm_hour; int tm_mday;\n"
                "            int tm_mon; int tm_year; int tm_wday; int tm_yday;\n"
                "            int tm_isdst; };\n"
                "extern int timespec_get(struct timespec *, int);\n"
                "extern time_t time(time_t *);\n"
                "extern clock_t clock(void);\n"
                "extern double difftime(time_t, time_t);\n"
                "extern time_t mktime(struct tm *);\n"
                "extern struct tm *gmtime(const time_t *);\n"
                "extern struct tm *localtime(const time_t *);\n"
                "extern size_t strftime(char *, size_t, const char *, const struct tm *);\n"
                "extern char *asctime(const struct tm *);\n"
                "extern char *ctime(const time_t *);\n");
        }
        return true;
    }
    if (cf_str_eq(hdr, CF_STR_LIT("math.h"))) {
        if (!s_vhdr_seen[1]) {
            s_vhdr_seen[1] = 1;
            DEFINE_MACRO("M_PI", "3.14159265358979323846");
            DEFINE_MACRO("M_E",  "2.71828182845904523536");
            DEFINE_MACRO("INFINITY", "__cf_float_infinity");
            DEFINE_MACRO("NAN", "__cf_float_nan");
            cf_pp_define_macro(CF_STR_LIT("isinf"), CF_STR_LIT("__builtin_isinf(x)"),
                         (CfStr[]){CF_STR_LIT("x")}, 1, false, true);
            cf_pp_define_macro(CF_STR_LIT("isnan"), CF_STR_LIT("__builtin_isnan(x)"),
                         (CfStr[]){CF_STR_LIT("x")}, 1, false, true);
            cf_pp_define_macro(CF_STR_LIT("isfinite"), CF_STR_LIT("__builtin_isfinite(x)"),
                         (CfStr[]){CF_STR_LIT("x")}, 1, false, true);
            cf_pp_define_macro(CF_STR_LIT("signbit"), CF_STR_LIT("__builtin_signbit(x)"),
                         (CfStr[]){CF_STR_LIT("x")}, 1, false, true);
            cf_pp_emit_str(
                "extern double sqrt(double);\n"
                "extern double cbrt(double);\n"
                "extern double hypot(double, double);\n"
                "extern double fabs(double);\n"
                "extern double floor(double);\n"
                "extern double ceil(double);\n"
                "extern double round(double);\n"
                "extern double trunc(double);\n"
                "extern double sin(double);\n"
                "extern double cos(double);\n"
                "extern double tan(double);\n"
                "extern double asin(double);\n"
                "extern double acos(double);\n"
                "extern double atan(double);\n"
                "extern double atan2(double, double);\n"
                "extern double sinh(double);\n"
                "extern double cosh(double);\n"
                "extern double tanh(double);\n"
                "extern double pow(double, double);\n"
                "extern double exp(double);\n"
                "extern double log(double);\n"
                "extern double log2(double);\n"
                "extern double log10(double);\n"
                "extern double fmod(double, double);\n"
                "extern double fma(double, double, double);\n"
                "extern double ldexp(double, int);\n"
                "extern double frexp(double, int *);\n"
                "extern float sqrtf(float);\n"
                "extern float fabsf(float);\n"
                "extern float floorf(float);\n"
                "extern float roundf(float);\n"
                "extern float sinf(float);\n"
                "extern float cosf(float);\n"
                "extern float powf(float, float);\n");
        }
        return true;
    }
    if (cf_str_eq(hdr, CF_STR_LIT("wchar.h"))) {
        if (!s_vhdr_seen[25]) {
            s_vhdr_seen[25] = 1;
            cf_pp_emit_str(
                "extern size_t wcslen(const wchar_t *);\n"
                "extern int wcscmp(const wchar_t *, const wchar_t *);\n");
        }
        return true;
    }
    if (cf_str_eq(hdr, CF_STR_LIT("alloca.h"))) {
        DEFINE_MACRO("alloca", "__builtin_alloca");
        return true;
    }
    if (cf_str_eq(hdr, CF_STR_LIT("stdarg.h"))) {
        /* va_list, va_start and va_arg are compiler builtins. */
        return true;
    }
    if (cf_str_eq(hdr, CF_STR_LIT("sys/types.h"))) {
        if (!s_vhdr_seen[VH_WIN_TIME_T]) {
            s_vhdr_seen[VH_WIN_TIME_T] = 1;
            cf_pp_emit_str("typedef long long time_t;\n");
        }
        cf_pp_emit_str(
            "typedef long off_t;\n"
            "typedef int pid_t;\n"
            "typedef unsigned short mode_t;\n"
            "typedef long long ssize_t;\n"
            "typedef unsigned int dev_t;\n"
            "typedef unsigned short ino_t;\n"
            "typedef unsigned short uid_t;\n"
            "typedef unsigned short gid_t;\n");
        return true;
    }
    if (cf_str_eq(hdr, CF_STR_LIT("fcntl.h"))) {
        if (!s_vhdr_seen[9]) {
            s_vhdr_seen[9] = 1;
            DEFINE_MACRO("O_RDONLY", "0");
            DEFINE_MACRO("O_WRONLY", "1");
            DEFINE_MACRO("O_RDWR",   "2");
            DEFINE_MACRO("O_CREAT",  "256");
            DEFINE_MACRO("O_TRUNC",  "512");
            DEFINE_MACRO("O_APPEND", "8");
            DEFINE_MACRO("O_EXCL",   "1024");
            DEFINE_MACRO("O_BINARY", "32768");
            DEFINE_MACRO("O_TEXT",   "16384");
            cf_pp_emit_str("extern int _open(const char *, int, ...);\n"
                           "extern int _close(int);\n"
                           "extern int _read(int, void *, unsigned int);\n"
                           "extern int _write(int, const void *, unsigned int);\n"
                           "extern long long _lseek(int, long long, int);\n");
        }
        return true;
    }
    if (cf_str_eq(hdr, CF_STR_LIT("sys/stat.h"))) {
        if (!s_vhdr_seen[10]) {
            s_vhdr_seen[10] = 1;
            DEFINE_MACRO("S_IFMT",  "61440");
            DEFINE_MACRO("S_IFDIR", "16384");
            DEFINE_MACRO("S_IFREG", "32768");
            DEFINE_MACRO("S_IFCHR", "8192");
            DEFINE_MACRO("S_IFBLK", "24576");
            DEFINE_MACRO("S_IFIFO", "4096");
            DEFINE_MACRO("S_IFLNK", "40960");
            DEFINE_MACRO("S_IFSOCK", "49152");
            const CfStr mode_arg = CF_STR_LIT("m");
#define DEFINE_WIN_MODE_TEST(name, kind) \
            cf_pp_define_macro(CF_STR_LIT(#name), CF_STR_LIT("(((m) & S_IFMT) == " #kind ")"), \
                               &mode_arg, 1, false, true)
            DEFINE_WIN_MODE_TEST(S_ISREG, S_IFREG);
            DEFINE_WIN_MODE_TEST(S_ISDIR, S_IFDIR);
            DEFINE_WIN_MODE_TEST(S_ISCHR, S_IFCHR);
            DEFINE_WIN_MODE_TEST(S_ISBLK, S_IFBLK);
            DEFINE_WIN_MODE_TEST(S_ISFIFO, S_IFIFO);
            DEFINE_WIN_MODE_TEST(S_ISLNK, S_IFLNK);
            DEFINE_WIN_MODE_TEST(S_ISSOCK, S_IFSOCK);
#undef DEFINE_WIN_MODE_TEST
            DEFINE_MACRO("mkdir", "_mkdir");
            DEFINE_MACRO("chmod", "_chmod");
            cf_pp_emit_str(
                "struct stat {\n"
                "    unsigned int st_dev;\n"
                "    unsigned short st_ino;\n"
                "    unsigned short st_mode;\n"
                "    short st_nlink;\n"
                "    short st_uid;\n"
                "    short st_gid;\n"
                "    unsigned int st_rdev;\n"
                "    unsigned char __st_pad[4];\n"
                "    long long st_size;\n"
                "    long long st_atime;\n"
                "    long long st_mtime;\n"
                "    long long st_ctime;\n"
                "};\n"
                "extern int stat(const char *, struct stat *);\n"
                "extern int fstat(int, struct stat *);\n"
                "extern int _mkdir(const char *);\n"
                "extern int _chmod(const char *, int);\n"
                "extern int _unlink(const char *);\n");
        }
        return true;
    }
    return false;
}

bool cf_pp_inject_virtual_header(CfStr hdr) {
    if (cf_target_windows()) {
        if (cf_pp_inject_windows_header(hdr)) return true;
        /* <float.h> is target-independent; let the shared branch handle it.
         * Everything else that reached this point is a POSIX-only header (or
         * an unimplemented standard one such as <setjmp.h>) and must not get
         * a host layout. */
        if (!cf_str_eq(hdr, CF_STR_LIT("float.h")) &&
            !cf_str_eq(hdr, CF_STR_LIT("stdalign.h")) &&
            !cf_str_eq(hdr, CF_STR_LIT("stdnoreturn.h")))
#ifdef CF_EMBED
            return false; /* reported, with its line, as a header nobody provides */
#else
            cf_die(0, "header <%.*s> is not available for the Windows target", CF_STR_FMT(hdr));
#endif
    }
    if (cf_str_eq(hdr, CF_STR_LIT("assert.h"))) {
        const CfStr expr = CF_STR_LIT("condition");
        if (cf_pp_macro_defined(CF_STR_LIT("NDEBUG"))) {
            cf_pp_define_macro(CF_STR_LIT("assert"), CF_STR_LIT("((void)0)"), &expr, 1, false, true);
        } else {
            cf_pp_inject_virtual_header(CF_STR_LIT("stdio.h"));
            cf_pp_inject_virtual_header(CF_STR_LIT("stdlib.h"));
            cf_pp_define_macro(CF_STR_LIT("assert"),
                CF_STR_LIT("((void)((condition) || (fprintf(stderr, "
                           "\"%s:%d: %s: Assertion '%s' failed.\\n\", "
                           "__FILE__, __LINE__, __func__, #condition), abort(), 0)))"),
                &expr, 1, false, true);
        }
        /* C11 spells the keyword _Static_assert; <assert.h> provides the
         * lower-case macro that most code uses. */
        DEFINE_MACRO("static_assert", "_Static_assert");
    } else if (cf_str_eq(hdr, CF_STR_LIT("stdint.h")) || cf_str_eq(hdr, CF_STR_LIT("stddef.h")) ||
        cf_str_eq(hdr, CF_STR_LIT("stdbool.h")) || cf_str_eq(hdr, CF_STR_LIT("limits.h"))) {
        if (!s_vhdr_seen[0]) {
            s_vhdr_seen[0] = 1;
            inject_integer_literals();
            EMIT_DECLS(vdecl_limits_types, "typedef int64_t intmax_t;\ntypedef uint64_t uintmax_t;\n");
#ifdef PATH_MAX
            DEFINE_HOST_INT(PATH_MAX);
#endif
            DEFINE_MACRO("offsetof", "__builtin_offsetof");
            DEFINE_MACRO("INT8_MIN",   "(-128)");
            DEFINE_MACRO("INT8_MAX",   "127");
            DEFINE_MACRO("UINT8_MAX",  "255");
            DEFINE_MACRO("INT16_MIN",  "(-32768)");
            DEFINE_MACRO("INT16_MAX",  "32767");
            DEFINE_MACRO("UINT16_MAX", "65535");
            DEFINE_MACRO("INT32_MIN",  "(-2147483647 - 1)");
            DEFINE_MACRO("INT32_MAX",  "2147483647");
            DEFINE_MACRO("UINT32_MAX", "4294967295U");
            DEFINE_MACRO("INT64_MAX",  "9223372036854775807LL");
            DEFINE_MACRO("INT64_MIN",  "(-9223372036854775807LL - 1)");
            DEFINE_MACRO("UINT64_MAX", "18446744073709551615ULL");
            DEFINE_MACRO("INTPTR_MIN", "INT64_MIN");
            DEFINE_MACRO("INTPTR_MAX", "INT64_MAX");
            DEFINE_MACRO("UINTPTR_MAX", "UINT64_MAX");
            DEFINE_MACRO("INTMAX_MIN", "INT64_MIN");
            DEFINE_MACRO("INTMAX_MAX", "INT64_MAX");
            DEFINE_MACRO("UINTMAX_MAX", "UINT64_MAX");
            DEFINE_MACRO("INT_MAX",    "2147483647");
            DEFINE_MACRO("INT_MIN",    "(-2147483647 - 1)");
            DEFINE_MACRO("UINT_MAX",   "4294967295U");
            DEFINE_MACRO("CHAR_BIT",   "8");
            define_char_limits();
            define_wide_limits();
            DEFINE_MACRO("SCHAR_MIN",  "(-128)");
            DEFINE_MACRO("SCHAR_MAX",  "127");
            DEFINE_MACRO("UCHAR_MAX",  "255");
            DEFINE_MACRO("SHRT_MIN",   "(-32768)");
            DEFINE_MACRO("SHRT_MAX",   "32767");
            DEFINE_MACRO("USHRT_MAX",  "65535");
            DEFINE_MACRO("LONG_MIN",   "(-9223372036854775807L - 1)");
            DEFINE_MACRO("LONG_MAX",   "9223372036854775807L");
            DEFINE_MACRO("ULONG_MAX",  "18446744073709551615UL");
            DEFINE_MACRO("SIZE_MAX",   "18446744073709551615ULL");
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("inttypes.h"))) {
        if (!s_vhdr_seen[21]) {
            s_vhdr_seen[21] = 1;
            cf_pp_inject_virtual_header(CF_STR_LIT("stdint.h"));
            DEFINE_PRI_WIDTH(8);
            DEFINE_PRI_WIDTH(16);
            DEFINE_PRI_WIDTH(32);
            DEFINE_PRI_WIDTH(64);
            DEFINE_PRI_WIDTH(MAX);
            DEFINE_PRI_WIDTH(PTR);
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("stdatomic.h"))) {
        if (stdatomic_available()) inject_stdatomic();
    } else if (cf_str_eq(hdr, CF_STR_LIT("ptrauth.h"))) {
        inject_ptrauth();
    } else if (cf_str_eq(hdr, CF_STR_LIT("stdalign.h"))) {
        if (!s_vhdr_seen[18]) {
            s_vhdr_seen[18] = 1;
            DEFINE_MACRO("alignof", "_Alignof");
            DEFINE_MACRO("__alignof_is_defined", "1");
            DEFINE_MACRO("alignas", "_Alignas");
            DEFINE_MACRO("__alignas_is_defined", "1");
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("stdnoreturn.h"))) {
        DEFINE_MACRO("noreturn", "_Noreturn");
    } else if (cf_str_eq(hdr, CF_STR_LIT("float.h"))) {
        if (!s_vhdr_seen[VH_FLOAT]) {
            s_vhdr_seen[VH_FLOAT] = 1;
            /* IEEE binary32 / binary64.  `long double` is binary64 unless the
             * target gives it a native extended type: x87 80-bit on x86-64
             * SysV (64-bit mantissa, 16384 max exponent). */
            bool x87 = cf_uses_x87_quad();
            DEFINE_MACRO("FLT_RADIX", "2");
            DEFINE_MACRO("FLT_ROUNDS", "1");
            DEFINE_MACRO("FLT_EVAL_METHOD", "0");
            DEFINE_MACRO("FLT_MANT_DIG", "24");
            DEFINE_MACRO("DBL_MANT_DIG", "53");
            define_text_macro("LDBL_MANT_DIG", x87 ? "64" : "53");
            define_text_macro("DECIMAL_DIG", x87 ? "21" : "17");
            DEFINE_MACRO("FLT_DECIMAL_DIG", "9");
            DEFINE_MACRO("DBL_DECIMAL_DIG", "17");
            define_text_macro("LDBL_DECIMAL_DIG", x87 ? "21" : "17");
            DEFINE_MACRO("FLT_DIG", "6");
            DEFINE_MACRO("DBL_DIG", "15");
            define_text_macro("LDBL_DIG", x87 ? "18" : "15");
            DEFINE_MACRO("FLT_MIN_EXP", "(-125)");
            DEFINE_MACRO("DBL_MIN_EXP", "(-1021)");
            define_text_macro("LDBL_MIN_EXP", x87 ? "(-16381)" : "(-1021)");
            DEFINE_MACRO("FLT_MIN_10_EXP", "(-37)");
            DEFINE_MACRO("DBL_MIN_10_EXP", "(-307)");
            define_text_macro("LDBL_MIN_10_EXP", x87 ? "(-4931)" : "(-307)");
            DEFINE_MACRO("FLT_MAX_EXP", "128");
            DEFINE_MACRO("DBL_MAX_EXP", "1024");
            define_text_macro("LDBL_MAX_EXP", x87 ? "16384" : "1024");
            DEFINE_MACRO("FLT_MAX_10_EXP", "38");
            DEFINE_MACRO("DBL_MAX_10_EXP", "308");
            define_text_macro("LDBL_MAX_10_EXP", x87 ? "4932" : "308");
            DEFINE_MACRO("FLT_MAX", "3.40282347e+38F");
            DEFINE_MACRO("DBL_MAX", "1.7976931348623157e+308");
            define_text_macro("LDBL_MAX", x87 ? "1.18973149535723176502e+4932L"
                                              : "1.7976931348623157e+308");
            DEFINE_MACRO("FLT_EPSILON", "1.19209290e-07F");
            DEFINE_MACRO("DBL_EPSILON", "2.2204460492503131e-16");
            define_text_macro("LDBL_EPSILON", x87 ? "1.08420217248550443401e-19L"
                                                  : "2.2204460492503131e-16");
            DEFINE_MACRO("FLT_MIN", "1.17549435e-38F");
            DEFINE_MACRO("DBL_MIN", "2.2250738585072014e-308");
            define_text_macro("LDBL_MIN", x87 ? "3.36210314311209350626e-4932L"
                                              : "2.2250738585072014e-308");
            DEFINE_MACRO("FLT_TRUE_MIN", "1.40129846e-45F");
            DEFINE_MACRO("DBL_TRUE_MIN", "4.9406564584124654e-324");
            define_text_macro("LDBL_TRUE_MIN", x87 ? "3.64519953188247460253e-4951L"
                                                   : "4.9406564584124654e-324");
            DEFINE_MACRO("FLT_HAS_SUBNORM", "1");
            DEFINE_MACRO("DBL_HAS_SUBNORM", "1");
            DEFINE_MACRO("LDBL_HAS_SUBNORM", "1");
        }
#ifndef _WIN32
    } else if (cf_str_eq(hdr, CF_STR_LIT("math.h"))) {
        if (!s_vhdr_seen[1]) {
            s_vhdr_seen[1] = 1;
            DEFINE_MACRO("M_PI", "3.14159265358979323846");
            DEFINE_MACRO("M_E",  "2.71828182845904523536");
            DEFINE_MACRO("INFINITY", "__cf_float_infinity");
            DEFINE_MACRO("NAN", "__cf_float_nan");
            cf_pp_define_macro(CF_STR_LIT("isinf"), CF_STR_LIT("__builtin_isinf(x)"),
                         (CfStr[]){CF_STR_LIT("x")}, 1, false, true);
            cf_pp_define_macro(CF_STR_LIT("isnan"), CF_STR_LIT("__builtin_isnan(x)"),
                         (CfStr[]){CF_STR_LIT("x")}, 1, false, true);
            cf_pp_define_macro(CF_STR_LIT("isfinite"), CF_STR_LIT("__builtin_isfinite(x)"),
                         (CfStr[]){CF_STR_LIT("x")}, 1, false, true);
            cf_pp_define_macro(CF_STR_LIT("signbit"), CF_STR_LIT("__builtin_signbit(x)"),
                         (CfStr[]){CF_STR_LIT("x")}, 1, false, true);
            EMIT_DECLS(vdecl_math,
                "extern double sqrt(double);\n"
                "extern double cbrt(double);\n"
                "extern double hypot(double, double);\n"
                "extern double fabs(double);\n"
                "extern double copysign(double, double);\n"
                "extern double floor(double);\n"
                "extern double ceil(double);\n"
                "extern double round(double);\n"
                "extern double trunc(double);\n"
                "extern long lrint(double);\n"
                "extern double sin(double);\n"
                "extern double cos(double);\n"
                "extern double tan(double);\n"
                "extern double asin(double);\n"
                "extern double acos(double);\n"
                "extern double atan(double);\n"
                "extern double atan2(double, double);\n"
                "extern double sinh(double);\n"
                "extern double cosh(double);\n"
                "extern double tanh(double);\n"
                "extern double asinh(double);\n"
                "extern double acosh(double);\n"
                "extern double atanh(double);\n"
                "extern double pow(double, double);\n"
                "extern double exp(double);\n"
                "extern double exp2(double);\n"
                "extern double expm1(double);\n"
                "extern double log(double);\n"
                "extern double log1p(double);\n"
                "extern double log2(double);\n"
                "extern double log10(double);\n"
                "extern double fmod(double, double);\n"
                "extern double modf(double, double *);\n"
                "extern double fma(double, double, double);\n"
                "extern double scalbn(double, int);\n"
                "extern double ldexp(double, int);\n"
                "extern double frexp(double, int *);\n"
                "extern float sqrtf(float);\n"
                "extern float fabsf(float);\n"
                "extern float floorf(float);\n"
                "extern float roundf(float);\n"
                "extern float sinf(float);\n"
                "extern float cosf(float);\n"
                "extern float powf(float, float);\n"
                "extern float fmaf(float, float, float);\n"
            );
            if (cf_uses_quad() || (CF_ABI_DARWIN && g_cf.target_arch == ARCH_ARM64)) {
                EMIT_DECLS(vdecl_math_2,
                    "extern long double ldexpl(long double, int);\n"
                    "extern long double frexpl(long double, int *);\n"
                    "extern long double fabsl(long double);\n"
                );
            }
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("stdio.h"))) {
        if (!s_vhdr_seen[2]) {
            s_vhdr_seen[2] = 1;
            DEFINE_MACRO("EOF", "(-1)");
            DEFINE_HOST_INT(BUFSIZ);
            DEFINE_HOST_INT(FILENAME_MAX);
            DEFINE_HOST_INT(_IOFBF);
            DEFINE_HOST_INT(_IOLBF);
            DEFINE_HOST_INT(_IONBF);
            DEFINE_MACRO("SEEK_SET", "0");
            DEFINE_MACRO("SEEK_CUR", "1");
            DEFINE_MACRO("SEEK_END", "2");
            EMIT_DECLS(vdecl_stdio,
                "typedef void FILE;\n"
                "extern int printf(const char *, ...);\n"
                "extern int fprintf(void *, const char *, ...);\n"
                "extern int snprintf(char *, size_t, const char *, ...);\n"
                "extern int sprintf(char *, const char *, ...);\n"
                "extern int puts(const char *);\n"
                "extern void perror(const char *);\n"
                "extern int fputs(const char *, void *);\n"
                "extern int putchar(int);\n"
                "extern int getchar(void);\n"
                "extern int fputc(int, void *);\n"
                "extern int fgetc(void *);\n"
                "extern int getc(void *);\n"
                "extern void rewind(void *);\n"
                "extern char *fgets(char *, int, void *);\n"
                "extern int fileno(void *);\n"
                "extern int feof(void *);\n"
                "extern int ferror(void *);\n"
                "extern void clearerr(void *);\n"
                "extern int ungetc(int, void *);\n"
                "extern void *fopen(const char *, const char *);\n"
                "extern FILE *freopen(const char *, const char *, FILE *);\n"
                "extern void *popen(const char *, const char *);\n"
                "extern int pclose(void *);\n"
                "extern size_t fread(void *, size_t, size_t, void *);\n"
                "extern size_t fwrite(const void *, size_t, size_t, void *);\n"
                "extern int fclose(void *);\n"
                "extern int fflush(void *);\n"
                "extern int setvbuf(FILE *, char *, int, size_t);\n"
                "extern int fseek(void *, long, int);\n"
                "extern long ftell(void *);\n"
                "extern int remove(const char *);\n"
                "extern int rename(const char *, const char *);\n"
                "extern int sscanf(const char *, const char *, ...);\n"
                "extern int fscanf(void *, const char *, ...);\n"
                "extern int vsnprintf(char *, size_t, const char *, va_list);\n"
                "extern int vsprintf(char *, const char *, va_list);\n"
                "extern int vfprintf(void *, const char *, va_list);\n"
                "extern int vprintf(const char *, va_list);\n"
                "extern void *stdin;\n"
                "extern void *stdout;\n"
                "extern void *stderr;\n"
            );
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("wchar.h"))) {
        if (!s_vhdr_seen[25]) {
            s_vhdr_seen[25] = 1;
            EMIT_DECLS(vdecl_wchar,
                "extern size_t wcslen(const wchar_t *);\n"
                "extern int wcscmp(const wchar_t *, const wchar_t *);\n"
            );
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("alloca.h"))) {
        DEFINE_MACRO("alloca", "__builtin_alloca");
#ifdef __linux__
    } else if (cf_str_eq(hdr, CF_STR_LIT("malloc.h"))) {
        if (!s_vhdr_seen[VH_MALLOC]) {
            s_vhdr_seen[VH_MALLOC] = 1;
            cf_pp_inject_virtual_header(CF_STR_LIT("stdlib.h"));
            EMIT_DECLS(vdecl_malloc, "extern size_t malloc_usable_size(void *);\n");
        }
#endif
    } else if (cf_str_eq(hdr, CF_STR_LIT("stdlib.h"))) {
        if (!s_vhdr_seen[3]) {
            s_vhdr_seen[3] = 1;
#ifdef __linux__
            cf_pp_inject_virtual_header(CF_STR_LIT("alloca.h"));
#endif
            DEFINE_MACRO("EXIT_SUCCESS", "0");
            DEFINE_MACRO("EXIT_FAILURE", "1");
            cf_pp_emit_str("extern unsigned long long __cf_tid(void);\n"); /* GPU thread index */
            EMIT_DECLS(vdecl_stdlib,
                "extern void *malloc(size_t);\n"
                "extern void *calloc(size_t, size_t);\n"
                "extern void *realloc(void *, size_t);\n"
                "extern void free(void *);\n"
                "extern char *getenv(const char *);\n"
                "extern int setenv(const char *, const char *, int);\n"
                "extern int unsetenv(const char *);\n"
                "extern char *realpath(const char *, char *);\n"
                "extern int mkstemp(char *);\n"
                "extern char *mkdtemp(char *);\n"
                "extern size_t mbstowcs(wchar_t *, const char *, size_t);\n"
                "extern size_t wcstombs(char *, const wchar_t *, size_t);\n"
                "extern int atoi(const char *);\n"
                "extern long atol(const char *);\n"
                "extern long long atoll(const char *);\n"
                "extern double atof(const char *);\n"
                /* The strto* family: same job as ato*, but they report where the
                   number ended and (for strtol/strtoull) take a base. */
                "extern long strtol(const char *, char **, int);\n"
                "extern unsigned long strtoul(const char *, char **, int);\n"
                "extern long long strtoll(const char *, char **, int);\n"
                "extern unsigned long long strtoull(const char *, char **, int);\n"
                "extern float strtof(const char *, char **);\n"
                "extern double strtod(const char *, char **);\n"
                "extern void exit(int);\n"
                "extern int atexit(void (*)(void));\n"
                "extern void abort(void);\n"
                "extern int rand(void);\n"
                "extern void srand(unsigned int);\n"
                "extern long random(void);\n"
                "extern void srandom(unsigned int);\n"
                "extern int abs(int);\n"
                "extern long long llabs(long long);\n"
                "extern void qsort(void *, size_t, size_t, int (*)(const void *, const void *));\n"
                "extern void *bsearch(const void *, const void *, size_t, size_t, int (*)(const void *, const void *));\n"
                "extern int system(const char *);\n"
            );
#if defined(__APPLE__) || __GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 36)
            EMIT_DECLS(vdecl_stdlib_2, "extern uint32_t arc4random_uniform(uint32_t);\n");
#endif
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("string.h"))) {
        if (!s_vhdr_seen[4]) {
            s_vhdr_seen[4] = 1;
            EMIT_DECLS(vdecl_string,
                "extern void *memcpy(void *, const void *, size_t);\n"
                "extern void *memmove(void *, const void *, size_t);\n"
                "extern void *memset(void *, int, size_t);\n"
                "extern int memcmp(const void *, const void *, size_t);\n"
                "extern void *memchr(const void *, int, size_t);\n"
                "extern void *memmem(const void *, size_t, const void *, size_t);\n"
                "extern size_t strlen(const char *);\n"
                "extern int strcmp(const char *, const char *);\n"
                "extern int strncmp(const char *, const char *, size_t);\n"
                "extern char *strcpy(char *, const char *);\n"
                "extern char *strncpy(char *, const char *, size_t);\n"
                "extern char *strcat(char *, const char *);\n"
                "extern char *strchr(const char *, int);\n"
                "extern char *strrchr(const char *, int);\n"
                "extern char *strstr(const char *, const char *);\n"
                "extern size_t strcspn(const char *, const char *);\n"
                "extern size_t strspn(const char *, const char *);\n"
                "extern char *strpbrk(const char *, const char *);\n"
                "extern char *strncat(char *, const char *, size_t);\n"
                "extern char *strdup(const char *);\n"
                "extern size_t strnlen(const char *, size_t);\n"
                "extern char *strerror(int);\n"
                "extern int strcasecmp(const char *, const char *);\n"
                "extern int strncasecmp(const char *, const char *, size_t);\n"
            );
#ifdef __linux__
            EMIT_DECLS(vdecl_string_2, "extern void explicit_bzero(void *, size_t);\n");
#endif
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("errno.h"))) {
        if (!s_vhdr_seen[7]) {
            s_vhdr_seen[7] = 1;
            DEFINE_HOST_INT(ENOENT);
            DEFINE_HOST_INT(ENOEXEC);
            DEFINE_HOST_INT(ENOSYS);
            DEFINE_HOST_INT(ENAMETOOLONG);
            DEFINE_HOST_INT(EPERM);
            DEFINE_HOST_INT(ESRCH);
            DEFINE_HOST_INT(ECHILD);
            DEFINE_HOST_INT(EINTR);
            DEFINE_HOST_INT(EIO);
            DEFINE_HOST_INT(EAGAIN);
            DEFINE_HOST_INT(EWOULDBLOCK);
            DEFINE_HOST_INT(EBADF);
            DEFINE_HOST_INT(EINPROGRESS);
            DEFINE_HOST_INT(ETIMEDOUT);
            DEFINE_HOST_INT(EADDRINUSE);
            DEFINE_HOST_INT(EACCES);
            DEFINE_HOST_INT(EEXIST);
            DEFINE_HOST_INT(EBUSY);
            DEFINE_HOST_INT(ENOLCK);
            DEFINE_HOST_INT(ENOTSUP);
            DEFINE_HOST_INT(EOPNOTSUPP);
            DEFINE_HOST_INT(ENXIO);
            DEFINE_HOST_INT(EOVERFLOW);
            DEFINE_HOST_INT(ENOTDIR);
            DEFINE_HOST_INT(ENOTTY);
            DEFINE_HOST_INT(EISDIR);
            DEFINE_HOST_INT(EINVAL);
            DEFINE_HOST_INT(EPIPE);
            DEFINE_HOST_INT(ESPIPE);
            DEFINE_HOST_INT(ENOSPC);
            DEFINE_HOST_INT(EDOM);
            DEFINE_HOST_INT(EILSEQ);
            DEFINE_HOST_INT(ERANGE);
#ifdef ELIBACC
            DEFINE_HOST_INT(ELIBACC);
            DEFINE_HOST_INT(ELIBBAD);
            DEFINE_HOST_INT(ELIBSCN);
            DEFINE_HOST_INT(ELIBMAX);
            DEFINE_HOST_INT(ELIBEXEC);
#endif
#if defined(__ANDROID__)
            EMIT_DECLS(vdecl_errno, "extern int *__errno(void);\n");
            DEFINE_MACRO("errno", "(*__errno())");
#elif defined(__linux__)
            EMIT_DECLS(vdecl_errno_2, "extern int *__errno_location(void);\n");
            DEFINE_MACRO("errno", "(*__errno_location())");
#elif defined(__APPLE__)
            /* errno is (*__error()) on Darwin: the accessor is the portable
             * thing to declare, and the symbol itself is not linkable there. */
            EMIT_DECLS(vdecl_errno_3,
                "extern int errno;\n"
                "extern int *__error(void);\n"
            );
            if (g_cf.cli_flags & CLI_HOSTED_OBJ) DEFINE_MACRO("errno", "(*__error())");
#else
            EMIT_DECLS(vdecl_errno_types, "extern int errno;\n");
#endif
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("ctype.h"))) {
        if (!s_vhdr_seen[6]) {
            s_vhdr_seen[6] = 1;
            EMIT_DECLS(vdecl_ctype,
                "extern int isalnum(int);\n"
                "extern int isalpha(int);\n"
                "extern int isascii(int);\n"
                "extern int iscntrl(int);\n"
                "extern int isdigit(int);\n"
                "extern int isgraph(int);\n"
                "extern int islower(int);\n"
                "extern int isprint(int);\n"
                "extern int ispunct(int);\n"
                "extern int isspace(int);\n"
                "extern int isupper(int);\n"
                "extern int isxdigit(int);\n"
                "extern int tolower(int);\n"
                "extern int toupper(int);\n"
            );
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("time.h"))) {
        if (!s_vhdr_seen[5]) {
            s_vhdr_seen[5] = 1;
#ifdef __APPLE__
            DEFINE_MACRO("CLOCK_REALTIME",  "0");
            DEFINE_MACRO("CLOCK_MONOTONIC", "6");
#else
            DEFINE_MACRO("CLOCK_REALTIME",  "0");
            DEFINE_MACRO("CLOCK_MONOTONIC", "1");
#endif
            inject_timespec();
            inject_tm();
            EMIT_DECLS(vdecl_time_types,
                "typedef long time_t;\n"
                "extern int clock_gettime(int, struct timespec *);\n"
                "extern int nanosleep(const struct timespec *, struct timespec *);\n"
                "extern time_t time(time_t *);\n"
                "extern time_t mktime(struct tm *);\n"
                "extern struct tm *gmtime(const time_t *);\n"
                "extern struct tm *localtime(const time_t *);\n"
                "extern struct tm *localtime_r(const time_t *, struct tm *);\n"
                "extern struct tm *gmtime_r(const time_t *, struct tm *);\n"
                "extern size_t strftime(char *, size_t, const char *, const struct tm *);\n"
                "extern char *asctime_r(const struct tm *, char *);\n"
                "extern char *ctime_r(const time_t *, char *);\n"
            );
#ifdef __linux__
            DEFINE_HOST_INT(TIMER_ABSTIME);
            EMIT_DECLS(vdecl_time_types_2, "extern int clock_nanosleep(int, int, const struct timespec *, struct timespec *);\n");
#endif
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("cfabric/mmio.h")) || cf_str_eq(hdr, CF_STR_LIT("mmio.h"))) {
        /* Intrinsics recognized natively by c_synth.c */

    /* ---- Hosted / POSIX surface ------------------------------------------
     * Only real host symbols are declared, and every constant is taken from the
     * platform headers rather than remembered: these files describe an ABI, and
     * a wrong layout or mutex initialiser can corrupt memory at run time.
     *
     * On a target with no host libc (wasm, --bare-metal, Verilog) these resolve
     * to nothing, and the emit stage reports
     * `unresolved external symbol 'X' (not available for this target)`. */
    } else if (cf_str_eq(hdr, CF_STR_LIT("sys/types.h"))) {
        inject_sys_types();
    } else if (cf_str_eq(hdr, CF_STR_LIT("termios.h"))) {
        inject_termios();
    } else if (cf_str_eq(hdr, CF_STR_LIT("sys/socket.h"))) {
        inject_socket();
    } else if (cf_str_eq(hdr, CF_STR_LIT("net/if.h"))) {
        if (!s_vhdr_seen[VH_NET_IF]) {
            s_vhdr_seen[VH_NET_IF] = 1;
            DEFINE_HOST_INT(IF_NAMESIZE);
#ifdef IFNAMSIZ
            DEFINE_HOST_INT(IFNAMSIZ);
#endif
#ifdef __linux__
            HostField fields[] = { HOST_ARRAY(ifreq, ifr_name, char), HOST_FIELD(ifreq, ifr_ifindex) };
            EMIT_HOST_STRUCT(ifreq, fields);
#endif
            EMIT_DECLS(vdecl_net_if,
                "extern unsigned int if_nametoindex(const char *);\n"
                        "extern char *if_indextoname(unsigned int, char *);\n");
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("sys/un.h"))) {
        if (!s_vhdr_seen[VH_UNIX]) {
            s_vhdr_seen[VH_UNIX] = 1;
            inject_socket();
            HostField fields[] = {
#ifdef __APPLE__
                HOST_FIELD(sockaddr_un, sun_len),
#endif
                HOST_TYPED(sockaddr_un, sun_family, sa_family_t), HOST_ARRAY(sockaddr_un, sun_path, char),
            };
            EMIT_HOST_STRUCT(sockaddr_un, fields);
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("netinet/in.h"))) {
        inject_inet();
    } else if (cf_str_eq(hdr, CF_STR_LIT("netinet/tcp.h"))) {
        inject_inet();
        DEFINE_HOST_INT(TCP_NODELAY);
    } else if (cf_str_eq(hdr, CF_STR_LIT("arpa/inet.h"))) {
        if (!s_vhdr_seen[VH_ARPA_INET]) {
            s_vhdr_seen[VH_ARPA_INET] = 1;
            inject_inet();
            EMIT_DECLS(vdecl_arpa_inet,
                "extern in_addr_t inet_addr(const char *);\n"
                "extern int inet_pton(int, const char *, void *);\n"
                "extern const char *inet_ntop(int, const void *, char *, socklen_t);\n"
            );
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("netdb.h"))) {
        if (!s_vhdr_seen[VH_NETDB]) {
            s_vhdr_seen[VH_NETDB] = 1;
            inject_inet();
            HostField addresses[] = {
                HOST_FIELD(addrinfo, ai_flags), HOST_FIELD(addrinfo, ai_family),
                HOST_FIELD(addrinfo, ai_socktype), HOST_FIELD(addrinfo, ai_protocol),
                HOST_TYPED(addrinfo, ai_addrlen, socklen_t), HOST_TYPED(addrinfo, ai_addr, struct sockaddr *),
                HOST_TYPED(addrinfo, ai_canonname, char *), HOST_TYPED(addrinfo, ai_next, struct addrinfo *),
            };
            EMIT_HOST_STRUCT(addrinfo, addresses);
            HostField services[] = {
                HOST_TYPED(servent, s_name, char *), HOST_TYPED(servent, s_aliases, char **),
                HOST_FIELD(servent, s_port), HOST_TYPED(servent, s_proto, char *),
            };
            EMIT_HOST_STRUCT(servent, services);
            DEFINE_HOST_INT(AI_PASSIVE);
            DEFINE_HOST_INT(AI_CANONNAME);
            DEFINE_HOST_INT(AI_NUMERICHOST);
            DEFINE_HOST_INT(AI_NUMERICSERV);
            EMIT_DECLS(vdecl_netdb,
                "extern int getaddrinfo(const char *, const char *, const struct addrinfo *, struct addrinfo **);\n"
                "extern void freeaddrinfo(struct addrinfo *);\n"
                "extern const char *gai_strerror(int);\n"
                "extern struct servent *getservbyname(const char *, const char *);\n"
                "extern struct servent *getservbyport(int, const char *);\n"
            );
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("unistd.h"))) {
        if (!s_vhdr_seen[8]) {
            s_vhdr_seen[8] = 1;
            inject_sys_types();
            DEFINE_MACRO("STDIN_FILENO",  "0");
            DEFINE_MACRO("STDOUT_FILENO", "1");
            DEFINE_MACRO("STDERR_FILENO", "2");
            DEFINE_HOST_INT(F_OK);
            DEFINE_HOST_INT(R_OK);
            DEFINE_HOST_INT(W_OK);
            DEFINE_HOST_INT(X_OK);
            DEFINE_HOST_INT(_SC_NPROCESSORS_ONLN);
            DEFINE_HOST_INT(_SC_PAGESIZE);
            EMIT_DECLS(vdecl_unistd,
                "extern ssize_t read(int, void *, size_t);\n"
                "extern ssize_t write(int, const void *, size_t);\n"
                "extern ssize_t pread(int, void *, size_t, off_t);\n"
                "extern ssize_t pwrite(int, const void *, size_t, off_t);\n"
                "extern off_t lseek(int, off_t, int);\n"
                "extern int truncate(const char *, off_t);\n"
                "extern int ftruncate(int, off_t);\n"
                "extern int fsync(int);\n"
                "extern void sync(void);\n"
                "extern int fchown(int, uid_t, gid_t);\n"
                "extern int close(int);\n"
                "extern int dup(int);\n"
                "extern int pipe(int *);\n"
                "extern long sysconf(int);\n"
                "extern int getpagesize(void);\n"
                "extern int isatty(int);\n"
                "extern char *ttyname(int);\n"
                "extern int ttyname_r(int, char *, size_t);\n"
                "extern int chdir(const char *);\n"
                "extern int chroot(const char *);\n"
                "extern char *getcwd(char *, size_t);\n"
                "extern int access(const char *, int);\n"
                "extern int rmdir(const char *);\n"
                "extern ssize_t readlink(const char *, char *, size_t);\n"
                "extern int symlink(const char *, const char *);\n"
                "extern int unlink(const char *);\n"
                "extern unsigned int sleep(unsigned int);\n"
                "extern unsigned int alarm(unsigned int);\n"
                "extern int usleep(unsigned int);\n"
                "extern int pause(void);\n"
                "extern int nice(int);\n"
                "extern int getpid(void);\n"
                "extern int gethostname(char *, size_t);\n"
                "extern pid_t getpgid(pid_t);\n"
                "extern uid_t getuid(void);\n"
                "extern uid_t geteuid(void);\n"
                "extern gid_t getgid(void);\n"
                "extern gid_t getegid(void);\n"
                "extern int setuid(uid_t);\n"
                "extern int seteuid(uid_t);\n"
                "extern int setgid(gid_t);\n"
                "extern int setegid(gid_t);\n"
                "extern pid_t setsid(void);\n"
                /* Used by the parallel --link workers. */
                "extern int fork(void);\n"
                "extern int dup2(int, int);\n"
                "extern int execl(const char *, const char *, ...);\n"
                "extern int execlp(const char *, const char *, ...);\n"
                "extern int execv(const char *, char *const *);\n"
                "extern void _exit(int);\n"
            );
#ifdef __linux__
            EMIT_DECLS(vdecl_unistd_2, "extern long syscall(long, ...);\n");
#endif
#ifdef __APPLE__
            /* Reached by a CFabric-compiled runtime.c, which has no <__APPLE__>
             * and so cannot include <libkern/OSCacheControl.h> itself.  Darwin's
             * symbol, declared only when CFabric was built there. */
            EMIT_DECLS(vdecl_unistd_3, "extern void sys_icache_invalidate(void *, size_t);\n");
#endif
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("pwd.h"))) {
        if (!s_vhdr_seen[29]) {
            s_vhdr_seen[29] = 1;
            inject_sys_types();
            HostField fields[] = {
                HOST_TYPED(passwd, pw_name, char *), HOST_TYPED(passwd, pw_passwd, char *),
                HOST_FIELD(passwd, pw_uid), HOST_FIELD(passwd, pw_gid),
                HOST_TYPED(passwd, pw_gecos, char *), HOST_TYPED(passwd, pw_dir, char *),
                HOST_TYPED(passwd, pw_shell, char *),
            };
            EMIT_HOST_STRUCT(passwd, fields);
            EMIT_DECLS(vdecl_pwd_types, "extern struct passwd *getpwuid(uid_t);\n"
                        "extern struct passwd *getpwnam(const char *);\n");
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("grp.h"))) {
        if (!s_vhdr_seen[VH_GRP]) {
            s_vhdr_seen[VH_GRP] = 1;
            inject_sys_types();
#ifdef __linux__
            EMIT_DECLS(vdecl_grp_types, "extern int setgroups(size_t, const gid_t *);\n");
#else
            EMIT_DECLS(vdecl_grp_types_2, "extern int setgroups(int, const gid_t *);\n");
#endif
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("dirent.h"))) {
        if (!s_vhdr_seen[22]) {
            s_vhdr_seen[22] = 1;
            inject_dirent();
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("semaphore.h"))) {
        if (!s_vhdr_seen[24]) {
            s_vhdr_seen[24] = 1;
            char failed[48];
            snprintf(failed, sizeof(failed), "((sem_t *)0x%" PRIxPTR "ULL)", (uintptr_t)SEM_FAILED);
            cf_pp_define_macro(CF_STR_LIT("SEM_FAILED"), cf_str_cstr(failed), NULL, -1, false, false);
            EMIT_HOST_OPAQUE(sem_t);
            EMIT_DECLS(vdecl_semaphore,
                "extern sem_t *sem_open(const char *, int, ...);\n"
                "extern int sem_close(sem_t *);\n"
                "extern int sem_unlink(const char *);\n"
                "extern int sem_init(sem_t *, int, unsigned int);\n"
                "extern int sem_destroy(sem_t *);\n"
                "extern int sem_post(sem_t *);\n"
                "extern int sem_wait(sem_t *);\n"
                "extern int sem_trywait(sem_t *);\n"
            );
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("signal.h"))) {
        if (!s_vhdr_seen[23]) {
            s_vhdr_seen[23] = 1;
            char text[64];
            snprintf(text, sizeof(text), "typedef %sint%zu_t sig_atomic_t;\n",
                     (sig_atomic_t)-1 > 0 ? "u" : "", sizeof(sig_atomic_t) * 8);
            cf_pp_emit_str(text);
            DEFINE_HOST_INT(SIGHUP);
            DEFINE_HOST_INT(SIGINT);
            DEFINE_HOST_INT(SIGILL);
            DEFINE_HOST_INT(SIGABRT);
            DEFINE_HOST_INT(SIGFPE);
            DEFINE_HOST_INT(SIGSEGV);
            DEFINE_HOST_INT(SIGTERM);
            DEFINE_HOST_INT(SIGQUIT);
            DEFINE_HOST_INT(SIGTRAP);
            DEFINE_HOST_INT(SIGBUS);
            DEFINE_HOST_INT(SIGKILL);
            DEFINE_HOST_INT(SIGUSR1);
            DEFINE_HOST_INT(SIGUSR2);
            DEFINE_HOST_INT(SIGPIPE);
            DEFINE_HOST_INT(SIGALRM);
            DEFINE_HOST_INT(SIGCHLD);
            DEFINE_HOST_INT(SIGCONT);
            DEFINE_HOST_INT(SIGSTOP);
            DEFINE_HOST_INT(SIGTSTP);
            DEFINE_HOST_INT(SIGTTIN);
            DEFINE_HOST_INT(SIGTTOU);
            DEFINE_HOST_INT(SIGURG);
            DEFINE_HOST_INT(SIGXCPU);
            DEFINE_HOST_INT(SIGXFSZ);
            DEFINE_HOST_INT(SIGVTALRM);
            DEFINE_HOST_INT(SIGPROF);
            DEFINE_HOST_INT(SIGSYS);
            DEFINE_HOST_INT(SIGWINCH);
            DEFINE_HOST_INT(SIGIO);
#ifdef SIGPWR
            DEFINE_HOST_INT(SIGPWR);
#endif
#ifdef SIGPOLL
            DEFINE_HOST_INT(SIGPOLL);
#endif
            define_signal_handler(CF_STR_LIT("SIG_DFL"), (uintptr_t)SIG_DFL);
            define_signal_handler(CF_STR_LIT("SIG_IGN"), (uintptr_t)SIG_IGN);
            define_signal_handler(CF_STR_LIT("SIG_ERR"), (uintptr_t)SIG_ERR);
            DEFINE_HOST_INT(SIG_BLOCK);
            DEFINE_HOST_INT(SIG_SETMASK);
            DEFINE_HOST_INT(SIG_UNBLOCK);
            inject_sigset();
            inject_siginfo();
            EMIT_DECLS(vdecl_signal,
                "typedef void (*__cf_sighandler)(int);\n"
                "extern __cf_sighandler signal(int, __cf_sighandler);\n"
                "extern int raise(int);\n"
                "extern int kill(int, int);\n"
                "extern int sigemptyset(sigset_t *);\n"
                "extern int sigfillset(sigset_t *);\n"
                "extern int sigaddset(sigset_t *, int);\n"
                "extern int sigdelset(sigset_t *, int);\n"
                "extern int sigismember(const sigset_t *, int);\n"
                "extern int sigpending(sigset_t *);\n"
                "extern int sigwait(const sigset_t *, int *);\n"
                "extern int sigprocmask(int, const sigset_t *, sigset_t *);\n"
                "extern int pthread_sigmask(int, const sigset_t *, sigset_t *);\n"
            );
            inject_sigaction();
        }
#ifdef __linux__
    } else if (cf_str_eq(hdr, CF_STR_LIT("sys/syscall.h"))) {
#ifdef SYS_tkill
        DEFINE_HOST_INT(SYS_tkill);
        DEFINE_HOST_INT(__NR_tkill);
#endif
#ifdef SYS_process_vm_readv
        DEFINE_HOST_INT(SYS_process_vm_readv);
        DEFINE_HOST_INT(SYS_process_vm_writev);
        DEFINE_HOST_INT(__NR_process_vm_readv);
        DEFINE_HOST_INT(__NR_process_vm_writev);
#endif
    } else if (cf_str_eq(hdr, CF_STR_LIT("sys/ptrace.h"))) {
        if (!s_vhdr_seen[VH_PTRACE]) {
            s_vhdr_seen[VH_PTRACE] = 1;
            inject_sys_types();
            DEFINE_HOST_INT(PTRACE_TRACEME);
            DEFINE_HOST_INT(PTRACE_PEEKTEXT);
            DEFINE_HOST_INT(PTRACE_PEEKDATA);
            DEFINE_HOST_INT(PTRACE_PEEKUSER);
            DEFINE_HOST_INT(PTRACE_POKETEXT);
            DEFINE_HOST_INT(PTRACE_POKEDATA);
            DEFINE_HOST_INT(PTRACE_POKEUSER);
            DEFINE_HOST_INT(PTRACE_CONT);
            DEFINE_HOST_INT(PTRACE_KILL);
            DEFINE_HOST_INT(PTRACE_SINGLESTEP);
            DEFINE_HOST_INT(PTRACE_ATTACH);
            DEFINE_HOST_INT(PTRACE_DETACH);
            DEFINE_HOST_INT(PTRACE_SYSCALL);
#ifdef PT_GETREGS
            DEFINE_HOST_INT(PTRACE_GETREGS);
            DEFINE_HOST_INT(PTRACE_SETREGS);
#endif
/* Bionic can define the PT aliases without the underlying PTRACE constants. */
#if defined(PTRACE_GETFPREGS) || (defined(__GLIBC__) && defined(PT_GETFPREGS))
            DEFINE_HOST_INT(PTRACE_GETFPREGS);
            DEFINE_HOST_INT(PTRACE_SETFPREGS);
#endif
            DEFINE_HOST_INT(PTRACE_GETREGSET);
            DEFINE_HOST_INT(PTRACE_SETREGSET);
            DEFINE_HOST_INT(PTRACE_SETOPTIONS);
            DEFINE_HOST_INT(PTRACE_GETEVENTMSG);
#ifdef PT_GETEVENTMSG
            DEFINE_MACRO("PT_GETEVENTMSG", "PTRACE_GETEVENTMSG");
#endif
            DEFINE_HOST_INT(PTRACE_GETSIGINFO);
            DEFINE_HOST_INT(PTRACE_SETSIGINFO);
            DEFINE_HOST_INT(PTRACE_O_TRACESYSGOOD);
            DEFINE_HOST_INT(PTRACE_O_TRACEFORK);
            DEFINE_HOST_INT(PTRACE_O_TRACEVFORK);
            DEFINE_HOST_INT(PTRACE_O_TRACECLONE);
            DEFINE_HOST_INT(PTRACE_O_TRACEEXEC);
            DEFINE_HOST_INT(PTRACE_O_TRACEVFORKDONE);
            DEFINE_HOST_INT(PTRACE_O_TRACEEXIT);
            DEFINE_HOST_INT(PTRACE_EVENT_FORK);
            DEFINE_HOST_INT(PTRACE_EVENT_VFORK);
            DEFINE_HOST_INT(PTRACE_EVENT_CLONE);
            DEFINE_HOST_INT(PTRACE_EVENT_EXEC);
            DEFINE_HOST_INT(PTRACE_EVENT_VFORK_DONE);
            DEFINE_HOST_INT(PTRACE_EVENT_EXIT);
            EMIT_DECLS(vdecl_sys_ptrace, "extern long ptrace(int, ...);\n");
        }
#ifdef CF_HAS_ARM64_PTRACE
    } else if (cf_str_eq(hdr, CF_STR_LIT("asm/ptrace.h"))) {
        if (g_cf.target_arch == ARCH_ARM64) inject_arm64_ptrace();
#endif
#endif
    } else if (cf_str_eq(hdr, CF_STR_LIT("sys/wait.h"))) {
        if (!s_vhdr_seen[17]) {
            s_vhdr_seen[17] = 1;
            inject_sys_types();
            DEFINE_HOST_INT(WNOHANG);
            DEFINE_HOST_INT(WUNTRACED);
#ifdef __WALL
            DEFINE_HOST_INT(__WALL);
#endif
#ifdef WCONTINUED
            DEFINE_HOST_INT(WCONTINUED);
            DEFINE_WAIT_MACRO(WIFCONTINUED);
#endif
            DEFINE_WAIT_MACRO(WIFEXITED);
            DEFINE_WAIT_MACRO(WEXITSTATUS);
            DEFINE_WAIT_MACRO(WIFSIGNALED);
            DEFINE_WAIT_MACRO(WTERMSIG);
            DEFINE_WAIT_MACRO(WIFSTOPPED);
            DEFINE_WAIT_MACRO(WSTOPSIG);
            EMIT_DECLS(vdecl_sys_wait_types, "extern pid_t wait(int *);\n"
                        "extern pid_t waitpid(pid_t, int *, int);\n");
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("spawn.h"))) {
        if (!s_vhdr_seen[VH_SPAWN]) {
            s_vhdr_seen[VH_SPAWN] = 1;
            inject_sys_types();
            EMIT_HOST_OPAQUE(posix_spawn_file_actions_t);
            EMIT_HOST_OPAQUE(posix_spawnattr_t);
            DEFINE_HOST_INT(POSIX_SPAWN_SETPGROUP);
            EMIT_DECLS(vdecl_spawn_types,
                "extern int posix_spawn(pid_t *, const char *, const posix_spawn_file_actions_t *, "
                "const posix_spawnattr_t *, char *const *, char *const *);\n"
                "extern int posix_spawnp(pid_t *, const char *, const posix_spawn_file_actions_t *, "
                "const posix_spawnattr_t *, char *const *, char *const *);\n"
                "extern int posix_spawn_file_actions_init(posix_spawn_file_actions_t *);\n"
                "extern int posix_spawn_file_actions_destroy(posix_spawn_file_actions_t *);\n"
                "extern int posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t *, int, int);\n"
                "extern int posix_spawn_file_actions_addclose(posix_spawn_file_actions_t *, int);\n"
                "extern int posix_spawnattr_init(posix_spawnattr_t *);\n"
                "extern int posix_spawnattr_destroy(posix_spawnattr_t *);\n"
                "extern int posix_spawnattr_setpgroup(posix_spawnattr_t *, pid_t);\n"
                "extern int posix_spawnattr_setflags(posix_spawnattr_t *, short);\n"
            );
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("fcntl.h"))) {
        if (!s_vhdr_seen[9]) {
            s_vhdr_seen[9] = 1;
            DEFINE_MACRO("O_RDONLY", "0");
            DEFINE_MACRO("O_WRONLY", "1");
            DEFINE_MACRO("O_RDWR",   "2");
            DEFINE_HOST_INT(O_SYNC);
            DEFINE_HOST_INT(O_NONBLOCK);
            DEFINE_HOST_INT(O_NOCTTY);
#ifdef O_NOFOLLOW
            DEFINE_HOST_INT(O_NOFOLLOW);
#endif
#ifdef O_CLOEXEC
            DEFINE_HOST_INT(O_CLOEXEC);
#endif
            DEFINE_HOST_INT(F_GETFL);
            DEFINE_HOST_INT(F_SETFL);
            DEFINE_HOST_INT(F_GETFD);
            DEFINE_HOST_INT(F_SETFD);
            DEFINE_HOST_INT(FD_CLOEXEC);
            DEFINE_HOST_INT(F_GETLK);
            DEFINE_HOST_INT(F_SETLK);
            DEFINE_HOST_INT(F_SETLKW);
            DEFINE_HOST_INT(F_RDLCK);
            DEFINE_HOST_INT(F_WRLCK);
            DEFINE_HOST_INT(F_UNLCK);
            {
                HostField flock_fields[] = {
                    HOST_FIELD(flock, l_type), HOST_FIELD(flock, l_whence),
                    HOST_FIELD(flock, l_start), HOST_FIELD(flock, l_len),
                    HOST_FIELD(flock, l_pid),
                };
                EMIT_HOST_STRUCT(flock, flock_fields);
            }
#ifdef F_SETNOSIGPIPE
            DEFINE_HOST_INT(F_SETNOSIGPIPE);
#endif
#ifdef __APPLE__
            DEFINE_MACRO("O_CREAT",  "512");
            DEFINE_MACRO("O_TRUNC",  "1024");
            DEFINE_MACRO("O_APPEND", "8");
            DEFINE_MACRO("O_EXCL",   "2048");
#else
            DEFINE_MACRO("O_CREAT",  "64");
            DEFINE_MACRO("O_TRUNC",  "512");
            DEFINE_MACRO("O_APPEND", "1024");
            DEFINE_MACRO("O_EXCL",   "128");
#endif
            EMIT_DECLS(vdecl_fcntl,
                "extern int open(const char *, int, ...);\n"
                        "extern int fcntl(int, int, ...);\n");
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("sys/stat.h"))) {
        if (!s_vhdr_seen[10]) {
            s_vhdr_seen[10] = 1;
            inject_stat();
            char mode_type[48];
            snprintf(mode_type, sizeof(mode_type), "typedef uint%zu_t mode_t;\n", sizeof(mode_t) * 8);
            cf_pp_emit_str(mode_type);
            EMIT_DECLS(vdecl_sys_stat_types,
                "extern int stat(const char *, struct stat *);\n"
                "extern int lstat(const char *, struct stat *);\n"
                "extern int fstat(int, struct stat *);\n"
                "extern int chmod(const char *, mode_t);\n"
                "extern int fchmod(int, mode_t);\n"
                "extern int mkdir(const char *, mode_t);\n"
                "extern int mkfifo(const char *, mode_t);\n"
                "extern mode_t umask(mode_t);\n"
            );
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("sys/mount.h"))) {
#ifdef __APPLE__
        if (!s_vhdr_seen[VH_MOUNT]) {
            s_vhdr_seen[VH_MOUNT] = 1;
            HostField fs[] = {
                HOST_FIELD(statfs, f_bsize), HOST_FIELD(statfs, f_iosize),
                HOST_FIELD(statfs, f_blocks), HOST_FIELD(statfs, f_bfree),
                HOST_FIELD(statfs, f_bavail), HOST_FIELD(statfs, f_files),
                HOST_FIELD(statfs, f_ffree), HOST_FIELD(statfs, f_owner),
                HOST_FIELD(statfs, f_type),
                HOST_FIELD(statfs, f_flags), HOST_FIELD(statfs, f_fssubtype),
                HOST_ARRAY(statfs, f_fstypename, char),
                HOST_ARRAY(statfs, f_mntonname, char),
                HOST_ARRAY(statfs, f_mntfromname, char),
            };
            EMIT_HOST_STRUCT(statfs, fs);
            DEFINE_HOST_INT(MNT_RDONLY);
            DEFINE_HOST_INT(MNT_LOCAL);
            EMIT_DECLS(vdecl_sys_mount_types,
                "extern int statfs(const char *, struct statfs *);\n"
                "extern int fstatfs(int, struct statfs *);\n");
        }
#endif
    } else if (cf_str_eq(hdr, CF_STR_LIT("poll.h")) || cf_str_eq(hdr, CF_STR_LIT("sys/poll.h"))) {
        if (!s_vhdr_seen[VH_POLL]) {
            s_vhdr_seen[VH_POLL] = 1;
            char text[64];
            snprintf(text, sizeof(text), "typedef uint%zu_t nfds_t;\n", sizeof(nfds_t) * 8);
            cf_pp_emit_str(text);
            HostField fields[] = {
                HOST_FIELD(pollfd, fd), HOST_FIELD(pollfd, events), HOST_FIELD(pollfd, revents),
            };
            EMIT_HOST_STRUCT(pollfd, fields);
            DEFINE_HOST_INT(POLLIN);
            DEFINE_HOST_INT(POLLPRI);
            DEFINE_HOST_INT(POLLOUT);
            DEFINE_HOST_INT(POLLERR);
            DEFINE_HOST_INT(POLLHUP);
            DEFINE_HOST_INT(POLLNVAL);
            EMIT_DECLS(vdecl_sys_poll_types, "extern int poll(struct pollfd *, nfds_t, int);\n");
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("sys/select.h"))) {
        inject_select();
    } else if (cf_str_eq(hdr, CF_STR_LIT("sys/time.h"))) {
        if (!s_vhdr_seen[20]) {
            s_vhdr_seen[20] = 1;
            inject_select();
            HostField zone[] = { HOST_FIELD(timezone, tz_minuteswest), HOST_FIELD(timezone, tz_dsttime) };
            EMIT_HOST_STRUCT(timezone, zone);
            HostField timer[] = {
                HOST_NESTED(itimerval, it_interval, timeval), HOST_NESTED(itimerval, it_value, timeval),
            };
            EMIT_HOST_STRUCT(itimerval, timer);
            DEFINE_HOST_INT(ITIMER_REAL);
            DEFINE_HOST_INT(ITIMER_VIRTUAL);
            DEFINE_HOST_INT(ITIMER_PROF);
            EMIT_DECLS(vdecl_sys_time_types, "extern int gettimeofday(struct timeval *, void *);\n"
                        "extern int getitimer(int, struct itimerval *);\n"
                        "extern int setitimer(int, const struct itimerval *, struct itimerval *);\n"
                        "extern int utimes(const char *, const struct timeval *);\n"
                        "extern int futimes(int, const struct timeval *);\n");
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("sys/uio.h"))) {
        if (!s_vhdr_seen[VH_UIO]) {
            s_vhdr_seen[VH_UIO] = 1;
            inject_sys_types();
            HostField fields[] = { HOST_TYPED(iovec, iov_base, void *), HOST_TYPED(iovec, iov_len, size_t) };
            EMIT_HOST_STRUCT(iovec, fields);
            EMIT_DECLS(vdecl_sys_uio_types, "extern ssize_t readv(int, const struct iovec *, int);\n"
                        "extern ssize_t writev(int, const struct iovec *, int);\n");
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("sys/shm.h"))) {
        if (!s_vhdr_seen[VH_SHM]) {
            s_vhdr_seen[VH_SHM] = 1;
            EMIT_DECLS(vdecl_sys_shm,
                "extern void *shmat(int, const void *, int);\n"
                        "extern int shmdt(const void *);\n");
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("sys/xattr.h"))) {
        if (!s_vhdr_seen[VH_XATTR]) {
            s_vhdr_seen[VH_XATTR] = 1;
            inject_sys_types();
#ifdef __APPLE__
            EMIT_DECLS(vdecl_sys_xattr,
                "extern ssize_t listxattr(const char *, char *, size_t, int);\n"
                        "extern ssize_t getxattr(const char *, const char *, void *, size_t, uint32_t, int);\n"
                        "extern int setxattr(const char *, const char *, const void *, size_t, uint32_t, int);\n");
#else
            EMIT_DECLS(vdecl_sys_xattr_2,
                "extern ssize_t listxattr(const char *, char *, size_t);\n"
                        "extern ssize_t getxattr(const char *, const char *, void *, size_t);\n"
                        "extern int setxattr(const char *, const char *, const void *, size_t, int);\n");
#endif
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("sys/ioctl.h"))) {
        if (!s_vhdr_seen[VH_IOCTL]) {
            s_vhdr_seen[VH_IOCTL] = 1;
            HostField fields[] = {
                HOST_FIELD(winsize, ws_row), HOST_FIELD(winsize, ws_col),
                HOST_FIELD(winsize, ws_xpixel), HOST_FIELD(winsize, ws_ypixel),
            };
            EMIT_HOST_STRUCT(winsize, fields);
#ifdef __APPLE__
            /* Darwin's _IOR/_IOW macros spell their request type this way. */
            cf_pp_emit_str("typedef unsigned int __uint32_t;\n");
#endif
            DEFINE_MACRO("FIONREAD", STRINGIFY_HOST(FIONREAD));
            DEFINE_MACRO("FIONBIO", STRINGIFY_HOST(FIONBIO));
            DEFINE_MACRO("TIOCGWINSZ", STRINGIFY_HOST(TIOCGWINSZ));
            DEFINE_MACRO("TIOCSWINSZ", STRINGIFY_HOST(TIOCSWINSZ));
            CfStr args[] = {CF_STR_LIT("type"), CF_STR_LIT("number"), CF_STR_LIT("payload")};
            cf_pp_define_macro(CF_STR_LIT("_IO"), CF_STR_LIT(STRINGIFY_HOST(_IO(type, number))),
                         args, 2, false, true);
            DEFINE_TYPED_IOCTL(_IOR, args);
            DEFINE_TYPED_IOCTL(_IOW, args);
            DEFINE_TYPED_IOCTL(_IOWR, args);
#ifdef SIOCGIFINDEX
            DEFINE_HOST_INT(SIOCGIFINDEX);
#endif
#if defined(__linux__) && !defined(__GLIBC__)
            EMIT_DECLS(vdecl_sys_ioctl, "extern int ioctl(int, int, ...);\n");
#else
            EMIT_DECLS(vdecl_sys_ioctl_2, "extern int ioctl(int, unsigned long, ...);\n");
#endif
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("sys/resource.h"))) {
        if (!s_vhdr_seen[VH_RESOURCE]) {
            s_vhdr_seen[VH_RESOURCE] = 1;
            char text[64];
            snprintf(text, sizeof(text), "typedef uint%zu_t rlim_t;\n", 8 * sizeof(rlim_t));
            cf_pp_emit_str(text);
            HostField fields[] = {
                HOST_TYPED(rlimit, rlim_cur, rlim_t), HOST_TYPED(rlimit, rlim_max, rlim_t),
            };
            EMIT_HOST_STRUCT(rlimit, fields);
            DEFINE_HOST_INT(RLIMIT_CORE);
            DEFINE_HOST_INT(RLIMIT_NOFILE);
            DEFINE_HOST_INT(RLIMIT_STACK);
#ifdef RLIMIT_NPROC
            DEFINE_HOST_INT(RLIMIT_NPROC);
#endif
            snprintf(text, sizeof(text), "((rlim_t)%" PRIuMAX "ULL)", (uintmax_t)RLIM_INFINITY);
            cf_pp_define_macro(CF_STR_LIT("RLIM_INFINITY"), cf_str_cstr(text), NULL, -1, false, false);
            inject_select();
            HostField ru[] = {
                HOST_NESTED(rusage, ru_utime, timeval),
                HOST_NESTED(rusage, ru_stime, timeval),
            };
            EMIT_HOST_STRUCT(rusage, ru);
            DEFINE_HOST_INT(RUSAGE_SELF);
            DEFINE_HOST_INT(RUSAGE_CHILDREN);
            EMIT_DECLS(vdecl_sys_resource_types, "extern int getrlimit(int, struct rlimit *);\n"
                        "extern int setrlimit(int, const struct rlimit *);\n"
                        "extern int getrusage(int, struct rusage *);\n");
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("sys/file.h"))) {
        if (!s_vhdr_seen[26]) {
            s_vhdr_seen[26] = 1;
            DEFINE_HOST_INT(LOCK_SH);
            DEFINE_HOST_INT(LOCK_EX);
            DEFINE_HOST_INT(LOCK_NB);
            DEFINE_HOST_INT(LOCK_UN);
            EMIT_DECLS(vdecl_sys_file, "extern int flock(int, int);\n");
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("sys/utsname.h"))) {
        if (!s_vhdr_seen[30]) {
            s_vhdr_seen[30] = 1;
            HostField fields[] = {
                HOST_ARRAY(utsname, sysname, char), HOST_ARRAY(utsname, nodename, char),
                HOST_ARRAY(utsname, release, char), HOST_ARRAY(utsname, version, char),
                HOST_ARRAY(utsname, machine, char),
            };
            EMIT_HOST_STRUCT(utsname, fields);
            EMIT_DECLS(vdecl_sys_utsname_types, "extern int uname(struct utsname *);\n");
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("sys/mman.h"))) {
        if (!s_vhdr_seen[11]) {
            s_vhdr_seen[11] = 1;
            DEFINE_MACRO("PROT_NONE",   "0");
            DEFINE_MACRO("PROT_READ",   "1");
            DEFINE_MACRO("PROT_WRITE",  "2");
            DEFINE_MACRO("PROT_EXEC",   "4");
            DEFINE_MACRO("MAP_SHARED",  "1");
            DEFINE_MACRO("MAP_PRIVATE", "2");
            DEFINE_MACRO("MAP_FAILED",  "((void *)-1)");
            DEFINE_HOST_INT(MS_SYNC);
            DEFINE_HOST_INT(MS_ASYNC);
            DEFINE_HOST_INT(MS_INVALIDATE);
#ifdef __APPLE__
            DEFINE_MACRO("MAP_ANON", "4096");   /* 0x1000 */
            DEFINE_MACRO("MAP_JIT",  "2048");   /* 0x800 */
#else
            DEFINE_MACRO("MAP_ANON", "32");     /* 0x20 */
#endif
            EMIT_DECLS(vdecl_sys_mman,
                "extern void *mmap(void *, size_t, int, int, int, long);\n"
                "extern int munmap(void *, size_t);\n"
                "extern int mprotect(void *, size_t, int);\n"
                "extern int msync(void *, size_t, int);\n"
            );
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("dlfcn.h"))) {
        if (!s_vhdr_seen[12]) {
            s_vhdr_seen[12] = 1;
            DEFINE_HOST_INT(RTLD_LAZY);
            DEFINE_HOST_INT(RTLD_NOW);
            DEFINE_HOST_INT(RTLD_LOCAL);
            DEFINE_HOST_INT(RTLD_GLOBAL);
#ifdef RTLD_NOLOAD
            DEFINE_HOST_INT(RTLD_NOLOAD);
#endif
#ifdef __APPLE__
            DEFINE_MACRO("RTLD_DEFAULT", "((void *)-2)");
#else
            DEFINE_MACRO("RTLD_DEFAULT", "((void *)0)");
#endif
            DEFINE_MACRO("RTLD_NEXT", "((void *)-1)");
            EMIT_DECLS(vdecl_dlfcn,
                "typedef struct {\n"
                "    const char *dli_fname;\n"
                "    void       *dli_fbase;\n"
                "    const char *dli_sname;\n"
                "    void       *dli_saddr;\n"
                "} Dl_info;\n"
                "extern void *dlopen(const char *, int);\n"
                "extern void *dlsym(void *, const char *);\n"
                "extern char *dlerror(void);\n"
                "extern int dlclose(void *);\n"
                "extern int dladdr(const void *, Dl_info *);\n"
            );
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("pthread.h"))) {
        if (!s_vhdr_seen[13]) {
            s_vhdr_seen[13] = 1;
            EMIT_DECLS(vdecl_pthread_types, "typedef unsigned long pthread_t;\n");
            EMIT_HOST_OPAQUE(pthread_attr_t);
            EMIT_HOST_OPAQUE(pthread_mutex_t);
            EMIT_HOST_OPAQUE(pthread_mutexattr_t);
            EMIT_HOST_OPAQUE(pthread_cond_t);
            EMIT_HOST_OPAQUE(pthread_condattr_t);
            char key_type[64];
            snprintf(key_type, sizeof(key_type), "typedef %sint%zu_t pthread_key_t;\n",
                     (pthread_key_t)-1 > 0 ? "u" : "", 8 * sizeof(pthread_key_t));
            cf_pp_emit_str(key_type);
#ifdef __APPLE__
            EMIT_HOST_OPAQUE(pthread_once_t);
            static const pthread_once_t once = PTHREAD_ONCE_INIT;
            cf_pp_define_byte_initializer(CF_STR_LIT("PTHREAD_ONCE_INIT"), &once, sizeof(once));
#else
            EMIT_DECLS(vdecl_pthread_types_2, "typedef int pthread_once_t;\n");
            DEFINE_HOST_INT(PTHREAD_ONCE_INIT);
#endif
            DEFINE_HOST_INT(PTHREAD_MUTEX_RECURSIVE);
            DEFINE_HOST_INT(PTHREAD_CREATE_DETACHED);
            DEFINE_HOST_INT(PTHREAD_CREATE_JOINABLE);
            static const pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
            static const pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
            cf_pp_define_byte_initializer(CF_STR_LIT("PTHREAD_MUTEX_INITIALIZER"), &lock, sizeof(lock));
            cf_pp_define_byte_initializer(CF_STR_LIT("PTHREAD_COND_INITIALIZER"), &cond, sizeof(cond));
            inject_timespec();
            EMIT_DECLS(vdecl_pthread,
                "extern int pthread_attr_init(pthread_attr_t *);\n"
                "extern int pthread_attr_destroy(pthread_attr_t *);\n"
                "extern int pthread_attr_setstacksize(pthread_attr_t *, size_t);\n"
                "extern int pthread_attr_getdetachstate(const pthread_attr_t *, int *);\n"
                "extern int pthread_attr_setdetachstate(pthread_attr_t *, int);\n"
                "extern int pthread_create(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);\n"
                "extern pthread_t pthread_self(void);\n"
                "extern int pthread_equal(pthread_t, pthread_t);\n"
                "extern void pthread_exit(void *);\n"
                "extern int pthread_cancel(pthread_t);\n"
                "extern int pthread_join(pthread_t, void **);\n"
                "extern int pthread_once(pthread_once_t *, void (*)(void));\n"
                "extern int pthread_key_create(pthread_key_t *, void (*)(void *));\n"
                "extern int pthread_key_delete(pthread_key_t);\n"
                "extern void *pthread_getspecific(pthread_key_t);\n"
                "extern int pthread_setspecific(pthread_key_t, const void *);\n"
                "extern int pthread_mutexattr_init(pthread_mutexattr_t *);\n"
                "extern int pthread_mutexattr_destroy(pthread_mutexattr_t *);\n"
                "extern int pthread_mutexattr_settype(pthread_mutexattr_t *, int);\n"
                "extern int pthread_mutex_init(pthread_mutex_t *, const pthread_mutexattr_t *);\n"
                "extern int pthread_mutex_destroy(pthread_mutex_t *);\n"
                "extern int pthread_mutex_lock(pthread_mutex_t *);\n"
                "extern int pthread_mutex_unlock(pthread_mutex_t *);\n"
                "extern int pthread_mutex_trylock(pthread_mutex_t *);\n"
                "extern int pthread_condattr_init(pthread_condattr_t *);\n"
                "extern int pthread_condattr_destroy(pthread_condattr_t *);\n"
                "extern int pthread_cond_init(pthread_cond_t *, const pthread_condattr_t *);\n"
                "extern int pthread_cond_destroy(pthread_cond_t *);\n"
                "extern int pthread_cond_signal(pthread_cond_t *);\n"
                "extern int pthread_cond_broadcast(pthread_cond_t *);\n"
                "extern int pthread_cond_wait(pthread_cond_t *, pthread_mutex_t *);\n"
                "extern int pthread_cond_timedwait(pthread_cond_t *, pthread_mutex_t *, const struct timespec *);\n"
            );
#ifdef __linux__
            EMIT_DECLS(vdecl_pthread_types_3, "extern int pthread_condattr_setclock(pthread_condattr_t *, int);\n");
#endif
#ifdef __APPLE__
            /* The JIT write-protect toggle is part of the platform.  Declared in
             * its own call: a #ifdef inside a parenthesised argument list is
             * swallowed by the line-joining rule (the '#' then reaches the
             * tokenizer). */
            EMIT_DECLS(vdecl_pthread_2, "extern int pthread_jit_write_protect_np(int);\n");
#endif
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("setjmp.h"))) {
        if (!s_vhdr_seen[14]) {
            s_vhdr_seen[14] = 1;
            /* sizeof(jmp_buf) is 192 on Darwin/ARM64; oversized is safe on other
             * hosts because setjmp writes and longjmp reads the same bytes. */
#ifdef __APPLE__
            EMIT_DECLS(vdecl_setjmp_types, "typedef struct { long long __d[24]; } jmp_buf;\n");
#else
            EMIT_DECLS(vdecl_setjmp_types_2, "typedef struct { long long __d[32]; } jmp_buf;\n");
#endif
            EMIT_DECLS(vdecl_setjmp_types_3,
                "extern int setjmp(jmp_buf);\n"
                "extern void longjmp(jmp_buf, int);\n"
            );
            emit_host_opaque("__cf_sigjmp_storage", sizeof(sigjmp_buf), HOST_ALIGN(sigjmp_buf));
#ifdef __GLIBC__
            DEFINE_MACRO("sigsetjmp", "__sigsetjmp");
            EMIT_DECLS(vdecl_setjmp_types_4, "extern int __sigsetjmp(__cf_sigjmp_storage *, int);\n");
#else
            EMIT_DECLS(vdecl_setjmp_types_5, "extern int sigsetjmp(__cf_sigjmp_storage *, int);\n");
#endif
            EMIT_DECLS(vdecl_setjmp_types_6,
                "typedef __cf_sigjmp_storage sigjmp_buf[1];\n"
                "extern void siglongjmp(sigjmp_buf, int);\n"
            );
        }
    } else if (cf_str_eq(hdr, CF_STR_LIT("mach/mach_time.h"))) {
        if (!s_vhdr_seen[15]) {
            s_vhdr_seen[15] = 1;
            EMIT_DECLS(vdecl_mach_mach_time,
                "struct mach_timebase_info { unsigned int numer; unsigned int denom; };\n"
                "typedef struct mach_timebase_info mach_timebase_info_data_t;\n"
                "extern unsigned long long mach_absolute_time(void);\n"
                "extern int mach_timebase_info(mach_timebase_info_data_t *);\n"
            );
        }
#endif
    } else if (cf_str_eq(hdr, CF_STR_LIT("stdarg.h"))) {
        /* va_list, va_start and va_arg are compiler builtins. */
    } else if (cf_str_eq(hdr, CF_STR_LIT("libkern/OSCacheControl.h"))) {
        if (!s_vhdr_seen[16]) {
            s_vhdr_seen[16] = 1;
            EMIT_DECLS(vdecl_libkern_os_cache, "extern void sys_icache_invalidate(void *, size_t);\n");
        }
    } else {
        return false;
    }
    return true;
}
