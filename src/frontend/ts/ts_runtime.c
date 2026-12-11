#include "ts_value.h"
#include "cf_utf8.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RYU_OPTIMIZE_SIZE
#define d2s_buffered_n cf_ts_ryu_buffered_n
#define d2s_buffered cf_ts_ryu_buffered
#define d2s cf_ts_ryu_alloc
#include "ryu/d2s.c"
#undef d2s
#undef d2s_buffered
#undef d2s_buffered_n
#undef RYU_OPTIMIZE_SIZE

void *cf_ts_grow_buffer(void *data, size_t *capacity, size_t unit_size) {
    size_t next = *capacity ? *capacity * 2 : 8;
    if (next < *capacity || next > SIZE_MAX / unit_size) abort();
    void *result = realloc(data, next * unit_size);
    if (!result) abort();
    *capacity = next;
    return result;
}

void cf_ts_runtime_error(const char *message) {
    fprintf(stderr, "cfabric: TypeScript: %s\n", message);
    exit(EXIT_FAILURE);
}

CfTsString *cf_ts_new_string(size_t length) {
    if (length > (SIZE_MAX - sizeof(CfTsString)) / sizeof(uint16_t)) abort();
    CfTsString *string = malloc(sizeof(*string) + length * sizeof(*string->text));
    if (!string) abort();
    string->refs = 1;
    string->length = length;
    return string;
}

CfTsString *__cf_ts_string_retain(CfTsString *string) {
    if (string->refs) string->refs++;
    return string;
}

void __cf_ts_string_release(CfTsString *string) {
    if (string->refs && --string->refs == 0) free(string);
}

bool __cf_ts_string_equal(const CfTsString *left, const CfTsString *right) {
    return left == right || (left->length == right->length &&
           memcmp(left->text, right->text, left->length * sizeof(*left->text)) == 0);
}

/* Ryu supplies the shortest round-trip digits. Apply ECMAScript's rules
 * for choosing fixed point, the exponent spelling, and negative zero. */
size_t cf_ts_format_number(double number, char *text) {
    if (number == 0) {
        text[0] = '0';
        return 1;
    }

    char shortest[25];
    int size = cf_ts_ryu_buffered_n(number, shortest);
    const char *end = shortest + size;
    const char *exponent = memchr(shortest, 'E', (size_t)size);
    if (!exponent) {
        memcpy(text, shortest, (size_t)size);
        return (size_t)size;
    }
    const char *exp_digits = exponent + 1;
    bool negative_exp = *exp_digits == '-';
    if (negative_exp) exp_digits++;
    int exp = 0;
    for (const char *s = exp_digits; s < end; s++) exp = 10 * exp + (*s - '0');
    if (negative_exp) exp = -exp;

    char *out = text;
    const char *digits = shortest;
    if (*digits == '-') *out++ = *digits++;
    if (exp < -6 || exp >= 21) {
        size_t length = (size_t)(exponent - digits);
        memcpy(out, digits, length);
        out += length;
        *out++ = 'e';
        *out++ = negative_exp ? '-' : '+';
        length = (size_t)(end - exp_digits);
        memcpy(out, exp_digits, length);
        return (size_t)(out - text) + length;
    }

    int whole = exp + 1;
    if (whole <= 0) {
        *out++ = '0';
        *out++ = '.';
        while (whole < 0) { *out++ = '0'; whole++; }
    }
    for (; digits < exponent; digits++) {
        if (*digits == '.') continue;
        *out++ = *digits;
        if (exp >= 0 && --whole == 0 && digits + 1 < exponent) *out++ = '.';
    }
    while (whole > 0) { *out++ = '0'; whole--; }
    return (size_t)(out - text);
}

static CfTsAny *new_any(enum CfTsTag tag) {
    CfTsAny *value = malloc(sizeof(*value));
    if (!value) abort();
    value->lifetime.refs = 1;
    value->tag = tag;
    return value;
}

CfTsAny *__cf_ts_any_retain(CfTsAny *value) {
    if (value->lifetime.refs) value->lifetime.refs++;
    return value;
}

static void queue_release(CfTsAny **pending, CfTsAny *value) {
    if (!value->lifetime.refs || --value->lifetime.refs) return;
    value->lifetime.pending_release = *pending;
    *pending = value;
}

void __cf_ts_any_release(CfTsAny *value) {
    CfTsAny *pending = NULL;
    queue_release(&pending, value);
    /* A loop can build a chain much deeper than the source nesting limit. */
    while (pending) {
        value = pending;
        pending = value->lifetime.pending_release;
        if (value->tag == CF_TS_STRING) __cf_ts_string_release(value->as.string);
        if (value->tag == CF_TS_ARRAY || value->tag == CF_TS_OBJECT) {
            CfTsCollection *collection = value->as.collection;
            for (size_t i = 0; i < collection->length; i++) {
                CfTsProperty *entry = &collection->entries[i];
                if (entry->key) __cf_ts_string_release(entry->key);
                queue_release(&pending, entry->value);
            }
            free(collection->entries);
            free(collection->lookup);
        }
        free(value);
    }
}

CfTsAny *__cf_ts_any_empty(bool is_null) {
    static CfTsAny values[] = {{.tag = CF_TS_UNDEFINED}, {.tag = CF_TS_NULL}};
    return &values[is_null];
}

CfTsAny *__cf_ts_any_from_number(double number) {
    CfTsAny *value = new_any(CF_TS_NUMBER);
    value->as.number = number;
    return value;
}

CfTsAny *__cf_ts_any_from_bool(bool boolean) {
    static CfTsAny values[] = {
        {.tag = CF_TS_BOOLEAN, .as.boolean = false}, {.tag = CF_TS_BOOLEAN, .as.boolean = true},
    };
    return &values[boolean];
}

CfTsAny *cf_ts_box_owned_string(CfTsString *string) {
    CfTsAny *value = new_any(CF_TS_STRING);
    value->as.string = string;
    return value;
}

CfTsAny *__cf_ts_any_from_string(CfTsString *string) {
    return cf_ts_box_owned_string(__cf_ts_string_retain(string));
}

typedef struct {
    CfTsAny value;
    CfTsCollection collection;
} TsAggregate;

static CfTsAny *new_collection(enum CfTsTag tag) {
    TsAggregate *aggregate = malloc(sizeof(*aggregate));
    if (!aggregate) abort();
    *aggregate = (TsAggregate){.value = {.lifetime.refs = 1, .tag = tag,
                                         .as.collection = &aggregate->collection}};
    return &aggregate->value;
}

CfTsAny *__cf_ts_any_array(void) {
    return new_collection(CF_TS_ARRAY);
}

CfTsAny *__cf_ts_any_object(void) {
    return new_collection(CF_TS_OBJECT);
}

static void grow_collection(CfTsCollection *collection) {
    collection->entries = cf_ts_grow_buffer(collection->entries, &collection->capacity,
                                             sizeof(*collection->entries));
}

void __cf_ts_array_push(CfTsAny *array, CfTsAny *value) {
    CfTsCollection *collection = array->as.collection;
    if (collection->length == collection->capacity) grow_collection(collection);
    collection->entries[collection->length++] = (CfTsProperty){.value = __cf_ts_any_retain(value)};
}

static uint32_t array_index(const CfTsString *key) {
    if (!key->length || key->length > 10 || (key->length > 1 && key->text[0] == '0'))
        return UINT32_MAX;
    uint64_t n = 0;
    for (size_t i = 0; i < key->length; i++) {
        uint16_t c = key->text[i];
        if (c < '0' || c > '9') return UINT32_MAX;
        n = 10 * n + (c - '0');
    }
    return n < UINT32_MAX ? (uint32_t)n : UINT32_MAX;
}

static size_t *find_property(const CfTsCollection *collection, const CfTsString *key) {
    uint64_t hash = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < key->length; i++)
        hash = (hash ^ key->text[i]) * UINT64_C(1099511628211);
    size_t mask = collection->capacity * 2 - 1;
    size_t slot = (size_t)hash & mask;
    while (collection->lookup[slot]) {
        size_t entry = collection->lookup[slot] - 1;
        if (__cf_ts_string_equal(collection->entries[entry].key, key)) break;
        slot = (slot + 1) & mask;
    }
    return &collection->lookup[slot];
}

void __cf_ts_object_set(CfTsAny *object, CfTsString *key, CfTsAny *value) {
    CfTsCollection *collection = object->as.collection;
    size_t *slot = collection->capacity ? find_property(collection, key) : NULL;
    if (slot && *slot) {
        CfTsProperty *entry = &collection->entries[*slot - 1];
        CfTsAny *previous = entry->value;
        entry->value = __cf_ts_any_retain(value);
        __cf_ts_any_release(previous);
        return;
    }
    if (collection->length == collection->capacity) {
        grow_collection(collection);
        free(collection->lookup);
        collection->lookup = calloc(collection->capacity * 2, sizeof(*collection->lookup));
        if (!collection->lookup) abort();
        for (size_t i = 0; i < collection->length; i++)
            *find_property(collection, collection->entries[i].key) = i + 1;
        slot = find_property(collection, key);
    }
    collection->entries[collection->length] =
        (CfTsProperty){__cf_ts_string_retain(key), __cf_ts_any_retain(value), array_index(key)};
    *slot = ++collection->length;
}

static void expect_tag(const CfTsAny *value, enum CfTsTag tag, const char *name) {
    if (value->tag == tag) return;
    fprintf(stderr, "cfabric: TypeScript: expected %s at typed value boundary\n", name);
    exit(EXIT_FAILURE);
}

double __cf_ts_any_expect_number(const CfTsAny *value) {
    expect_tag(value, CF_TS_NUMBER, "number");
    return value->as.number;
}

bool __cf_ts_any_expect_bool(const CfTsAny *value) {
    expect_tag(value, CF_TS_BOOLEAN, "boolean");
    return value->as.boolean;
}

CfTsString *__cf_ts_any_expect_string(const CfTsAny *value) {
    expect_tag(value, CF_TS_STRING, "string");
    return __cf_ts_string_retain(value->as.string);
}

static void part_ascii(CfTsStringPart *part, const char *text, size_t length) {
    memcpy(part->ascii, text, length);
    part->length = length;
}

static void part_boolean(CfTsStringPart *part, bool value) {
    if (value) part_ascii(part, "true", 4);
    else part_ascii(part, "false", 5);
}

/* Characters stay in the original string or in the caller's scratch buffer. */
static void any_to_string_part(CfTsStringPart *part, const CfTsAny *value) {
    switch (value->tag) {
    case CF_TS_UNDEFINED: part_ascii(part, "undefined", 9); break;
    case CF_TS_NULL: part_ascii(part, "null", 4); break;
    case CF_TS_BOOLEAN: part_boolean(part, value->as.boolean); break;
    case CF_TS_NUMBER: part->length = cf_ts_format_number(value->as.number, part->ascii); break;
    case CF_TS_STRING:
        part->kind = CF_TS_PART_STRING;
        part->value.string = value->as.string;
        part->length = value->as.string->length;
        break;
    case CF_TS_OBJECT: part_ascii(part, "[object Object]", 15); break;
    case CF_TS_ARRAY: cf_ts_runtime_error("use JSON.stringify() to convert an array to text");
    }
}

static void part_to_string(CfTsStringPart *part) {
    switch (part->kind) {
    case CF_TS_PART_STRING: part->length = part->value.string->length; break;
    case CF_TS_PART_NUMBER: part->length = cf_ts_format_number(part->value.number, part->ascii); break;
    case CF_TS_PART_BOOLEAN: part_boolean(part, part->value.boolean != 0); break;
    case CF_TS_PART_ANY: any_to_string_part(part, part->value.any); break;
    default: abort();
    }
}

CfTsString *__cf_ts_join_parts(CfTsStringPart *parts, size_t count) {
    size_t length = 0;
    for (size_t i = 0; i < count; i++) {
        part_to_string(&parts[i]);
        if (parts[i].length > SIZE_MAX - length) abort();
        length += parts[i].length;
    }
    CfTsString *string = cf_ts_new_string(length);
    uint16_t *out = string->text;
    for (size_t i = 0; i < count; i++) {
        const CfTsStringPart *part = &parts[i];
        if (part->kind == CF_TS_PART_STRING) {
            memcpy(out, part->value.string->text, part->length * sizeof(*out));
        } else {
            for (size_t j = 0; j < part->length; j++) out[j] = (unsigned char)part->ascii[j];
        }
        out += part->length;
    }
    return string;
}

static CfTsAny *get_property(const CfTsAny *value, const CfTsString *key) {
    if (value->tag == CF_TS_OBJECT) {
        const CfTsCollection *object = value->as.collection;
        size_t property = object->capacity ? *find_property(object, key) : 0;
        if (property) return __cf_ts_any_retain(object->entries[property - 1].value);
    } else if (value->tag == CF_TS_ARRAY || value->tag == CF_TS_STRING) {
        static const uint16_t length_key[] = {'l', 'e', 'n', 'g', 't', 'h'};
        size_t length = value->tag == CF_TS_ARRAY ? value->as.collection->length : value->as.string->length;
        if (key->length == 6 && memcmp(key->text, length_key, sizeof(length_key)) == 0)
            return __cf_ts_any_from_number((double)length);
        uint32_t index = array_index(key);
        if (index != UINT32_MAX && index < length) {
            if (value->tag == CF_TS_ARRAY)
                return __cf_ts_any_retain(value->as.collection->entries[index].value);
            CfTsString *unit = cf_ts_new_string(1);
            unit->text[0] = value->as.string->text[index];
            return cf_ts_box_owned_string(unit);
        }
    }
    return __cf_ts_any_empty(false);
}

CfTsAny *__cf_ts_any_get(const CfTsAny *value, const CfTsAny *key) {
    if (value->tag == CF_TS_NULL || value->tag == CF_TS_UNDEFINED)
        cf_ts_runtime_error("cannot read a property of null or undefined");
    if (key->tag == CF_TS_STRING) return get_property(value, key->as.string);
    CfTsStringPart part = {.kind = CF_TS_PART_ANY, .value.any = key};
    CfTsString *name = __cf_ts_join_parts(&part, 1);
    CfTsAny *property = get_property(value, name);
    __cf_ts_string_release(name);
    return property;
}

typedef struct {
    char buffer[256];
    size_t used;
    uint32_t high;
} TsOutput;

static void write_codepoint(TsOutput *out, uint32_t c) {
    out->used += cf_utf8_encode(out->buffer + out->used, c);
    if (out->used > sizeof(out->buffer) - 4) {
        fwrite(out->buffer, 1, out->used, stdout);
        out->used = 0;
    }
}

static void write_codeunit(TsOutput *out, uint32_t c) {
    if (out->high) {
        uint32_t high = out->high;
        out->high = 0;
        if (c >= 0xdc00 && c <= 0xdfff) {
            write_codepoint(out, 0x10000 + ((high - 0xd800) << 10) + (c - 0xdc00));
            return;
        }
        write_codepoint(out, 0xfffd);
    }
    if (c >= 0xd800 && c < 0xdc00) out->high = c;
    else write_codepoint(out, c >= 0xdc00 && c <= 0xdfff ? 0xfffd : c);
}

void __cf_ts_log_parts(CfTsStringPart *parts, size_t count) {
    TsOutput out = {0};
    flockfile(stdout);
    for (size_t i = 0; i < count; i++) {
        CfTsStringPart *part = &parts[i];
        part_to_string(part);
        if (part->kind == CF_TS_PART_STRING) {
            const uint16_t *text = part->value.string->text;
            for (size_t j = 0; j < part->length; j++) write_codeunit(&out, text[j]);
        } else {
            for (size_t j = 0; j < part->length; j++) write_codeunit(&out, (unsigned char)part->ascii[j]);
        }
    }
    write_codeunit(&out, '\n');
    if (out.used) fwrite(out.buffer, 1, out.used, stdout);
    funlockfile(stdout);
}

void __cf_ts_string_log(const CfTsString *string) {
    CfTsStringPart part = {.kind = CF_TS_PART_STRING, .value.string = string};
    __cf_ts_log_parts(&part, 1);
}

static double numeric_primitive(const CfTsAny *value) {
    switch (value->tag) {
    case CF_TS_UNDEFINED: return NAN;
    case CF_TS_NULL: return 0;
    case CF_TS_BOOLEAN: return value->as.boolean;
    case CF_TS_NUMBER: return value->as.number;
    case CF_TS_STRING: case CF_TS_OBJECT: case CF_TS_ARRAY: break;
    }
    abort();
}

CfTsAny *__cf_ts_any_add(const CfTsAny *left, const CfTsAny *right) {
    if (left->tag == CF_TS_ARRAY || right->tag == CF_TS_ARRAY)
        cf_ts_runtime_error("array coercion in addition is unsupported");
    if (left->tag == CF_TS_STRING || right->tag == CF_TS_STRING ||
        left->tag == CF_TS_OBJECT || right->tag == CF_TS_OBJECT) {
        CfTsStringPart parts[] = {
            {.kind = CF_TS_PART_ANY, .value.any = left},
            {.kind = CF_TS_PART_ANY, .value.any = right},
        };
        return cf_ts_box_owned_string(__cf_ts_join_parts(parts, 2));
    }
    return __cf_ts_any_from_number(numeric_primitive(left) + numeric_primitive(right));
}

bool __cf_ts_any_equal(const CfTsAny *left, const CfTsAny *right) {
    if (left->tag != right->tag) return false;
    switch (left->tag) {
    case CF_TS_UNDEFINED: case CF_TS_NULL: return true;
    case CF_TS_BOOLEAN: return left->as.boolean == right->as.boolean;
    case CF_TS_NUMBER: return left->as.number == right->as.number;
    case CF_TS_STRING: return __cf_ts_string_equal(left->as.string, right->as.string);
    case CF_TS_ARRAY: case CF_TS_OBJECT: return left == right;
    }
    abort();
}

bool __cf_ts_any_truthy(const CfTsAny *value) {
    switch (value->tag) {
    case CF_TS_UNDEFINED: case CF_TS_NULL: return false;
    case CF_TS_BOOLEAN: return value->as.boolean;
    case CF_TS_NUMBER: return value->as.number != 0 && !isnan(value->as.number);
    case CF_TS_STRING: return value->as.string->length != 0;
    case CF_TS_ARRAY: case CF_TS_OBJECT: return true;
    }
    abort();
}

void *cf_ts_resolve_runtime(const char *name) {
#define RESOLVE(fn) if (strcmp(name, #fn) == 0) return (void *)(uintptr_t)&fn
    RESOLVE(__cf_ts_string_retain);
    RESOLVE(__cf_ts_string_release);
    RESOLVE(__cf_ts_string_equal);
    RESOLVE(__cf_ts_string_log);
    RESOLVE(__cf_ts_join_parts);
    RESOLVE(__cf_ts_log_parts);
    RESOLVE(__cf_ts_any_retain);
    RESOLVE(__cf_ts_any_release);
    RESOLVE(__cf_ts_any_empty);
    RESOLVE(__cf_ts_any_from_number);
    RESOLVE(__cf_ts_any_from_bool);
    RESOLVE(__cf_ts_any_from_string);
    RESOLVE(__cf_ts_any_expect_number);
    RESOLVE(__cf_ts_any_expect_bool);
    RESOLVE(__cf_ts_any_expect_string);
    RESOLVE(__cf_ts_any_add);
    RESOLVE(__cf_ts_any_equal);
    RESOLVE(__cf_ts_any_truthy);
    RESOLVE(__cf_ts_any_array);
    RESOLVE(__cf_ts_any_object);
    RESOLVE(__cf_ts_array_push);
    RESOLVE(__cf_ts_object_set);
    RESOLVE(__cf_ts_any_get);
    RESOLVE(__cf_ts_json_parse);
    RESOLVE(__cf_ts_json_stringify);
#undef RESOLVE
    return NULL;
}
