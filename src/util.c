#include "util.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

void cf_write_zeros(FILE *out, uint64_t count) {
    static const unsigned char zeros[256];
    while (count) {
        size_t chunk = count < sizeof(zeros) ? (size_t)count : sizeof(zeros);
        if (fwrite(zeros, 1, chunk, out) != chunk) return;
        count -= chunk;
    }
}

bool cf_write_file(const char *path, const void *data, size_t size) {
    FILE *out = fopen(path, "wb");
    if (!out) return false;
    if (size && (fwrite(data, 1, size, out) != size || ferror(out))) {
        int error = errno;
        fclose(out);
        errno = error;
        return false;
    }
    return fclose(out) == 0;
}

bool cf_wait_child(pid_t pid) {
    int status;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    return waited > 0 && status == 0;
}

static const unsigned char probe_marker[] = {
    0x43, 0x46, 0x56, 0x41, 0x4c, 0x41, 0x9b, 0xf2,
    0x6d, 0x38, 0xa5, 0x75, 0xce, 0xe9, 0x19, 0x07,
};

bool cf_c_probe_marker(FILE *out, bool string) {
    for (size_t i = 0; i < sizeof(probe_marker); i++)
        if (fprintf(out, string ? "\\%03o" : "%u,", (unsigned)probe_marker[i]) < 0) return false;
    return true;
}

bool cf_c_probe_begin(FILE *out) {
    return fputs("const unsigned char cfabric_layout_probe[] = {\n", out) != EOF &&
           cf_c_probe_marker(out, false);
}

bool cf_c_probe_u32(FILE *in, uint32_t *value) {
    uint32_t result = 0;
    for (unsigned shift = 0; shift < 32; shift += 8) {
        int byte = fgetc(in);
        if (byte == EOF) return false;
        result |= (uint32_t)byte << shift;
    }
    *value = result;
    return true;
}

static bool seek_probe(FILE *in) {
    size_t matched = 0;
    int byte;
    while ((byte = fgetc(in)) != EOF) {
        if (byte == probe_marker[matched]) {
            if (++matched == sizeof(probe_marker)) return true;
        } else {
            matched = byte == probe_marker[0];
        }
    }
    return false;
}

bool cf_c_probe(void *data, bool (*write)(FILE *, void *), bool (*read)(FILE *, void *),
                bool (*compile)(const char *, const char *)) {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp) tmp = "/tmp";
    char directory[PATH_MAX];
    int length = snprintf(directory, sizeof(directory), "%s/cfabric-layout-XXXXXX", tmp);
    if (length < 0 || (size_t)length >= sizeof(directory) || !mkdtemp(directory)) return false;
    char source[PATH_MAX + 16], object[PATH_MAX + 16];
    snprintf(source, sizeof(source), "%s/layout.c", directory);
    snprintf(object, sizeof(object), "%s/layout.o", directory);
    FILE *file = fopen(source, "w");
    bool ok = false;
    if (file) {
        ok = write(file, data);
        if (fclose(file)) ok = false;
    }
    if (ok) ok = compile(source, object);
    if (ok) {
        file = fopen(object, "rb");
        ok = file && seek_probe(file) && read(file, data);
        if (file) fclose(file);
    }
    unlink(source);
    unlink(object);
    rmdir(directory);
    return ok;
}
