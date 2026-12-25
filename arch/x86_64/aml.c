/* Read a static \_S5 package without executing firmware AML. */
#include <minux/string.h>
#include "acpi.h"

#define AML_MAX_NESTING 16 /* Bound the boot stack independently of namespace depth. */

struct aml {
    const uint8_t *pos, *end;
};

static const uint8_t *take(struct aml *s, size_t n)
{
    const uint8_t *p = s->pos;

    if (n > (size_t)(s->end - p))
        return NULL;
    s->pos += n;
    return p;
}

static int read_byte(struct aml *s)
{
    return s->pos < s->end ? *s->pos++ : -1;
}

/* PkgLength counts its own encoding, but not the preceding opcode. */
static bool read_package(struct aml *s, struct aml *body)
{
    int lead = read_byte(s);

    if (lead < 0)
        return false;
    unsigned int extra = lead >> 6;
    size_t size = extra ? lead & 0x0f : lead;
    const uint8_t *p = take(s, extra);

    if (!p || (extra && (lead & 0x30)))
        return false;
    for (unsigned int i = 0; i < extra; i++)
        size |= (size_t)p[i] << (4 + i * 8);
    if (size < 1 + extra)
        return false;
    body->pos = take(s, size - 1 - extra);
    body->end = s->pos;
    return body->pos != NULL;
}

static bool read_integer(struct aml *s, uint64_t *value)
{
    int op = read_byte(s);
    size_t width;

    switch (op) {
    case 0x00:
    case 0x01:
    case 0xff:
        *value = op == 0xff ? UINT64_MAX : (uint64_t)op;
        return true;
    case 0x0a: width = 1; break;
    case 0x0b: width = 2; break;
    case 0x0c: width = 4; break;
    case 0x0e: width = 8; break;
    default: return false;
    }
    const uint8_t *p = take(s, width);

    if (!p)
        return false;
    *value = 0;
    memcpy(value, p, width);
    return true;
}

/* A NameString's absolute depth suffices to distinguish \_S5 from a local _S5. */
static int read_name(struct aml *s, int depth, const uint8_t **path)
{
    if (s->pos < s->end && *s->pos == '\\') {
        depth = 0;
        s->pos++;
    } else {
        while (s->pos < s->end && *s->pos == '^') {
            if (!depth)
                return -1;
            depth--;
            s->pos++;
        }
    }
    if (s->pos == s->end)
        return -1;
    int count = 1;

    switch (*s->pos) {
    case 0x00: /* NullName */
        s->pos++;
        count = 0;
        break;
    case 0x2e: /* DualNamePrefix */
        s->pos++;
        count = 2;
        break;
    case 0x2f: /* MultiNamePrefix */
        s->pos++;
        count = read_byte(s);
        if (count <= 0)
            return -1;
        break;
    }
    const uint8_t *segments = take(s, 4 * count);

    if (!segments)
        return -1;
    if (path)
        *path = count ? segments : NULL;
    return depth + count;
}

/* Some firmware declares a region's base and size as named integers just
 * before the region. Remember those names within this term list only. */
struct region_args {
    const uint8_t *last, *previous;
};

static bool skip_named_data(struct aml *s, const uint8_t *name, struct region_args *args)
{
    struct aml body;
    uint64_t value;

    if (s->pos == s->end)
        return false;
    switch (*s->pos) {
    case 0x0d: /* String */
        while (s->pos < s->end)
            if (!*s->pos++)
                return true;
        return false;
    case 0x11: /* Buffer */
    case 0x12: /* Package */
    case 0x13: /* VarPackage */
        s->pos++;
        return read_package(s, &body);
    default:
        if (!read_integer(s, &value))
            return false;
        args->previous = args->last;
        args->last = name;
        return true;
    }
}

static bool skip_region_arg(struct aml *s, const struct region_args *args)
{
    uint64_t value;

    /* An unresolved NameString could call a method with additional operands. */
    if (s->end - s->pos >= 4 &&
        ((args->last && !memcmp(s->pos, args->last, 4)) ||
         (args->previous && !memcmp(s->pos, args->previous, 4)))) {
        s->pos += 4;
        return true;
    }
    return read_integer(s, &value);
}

static bool sleep_types(struct aml *s, uint8_t *typa, uint8_t *typb)
{
    struct aml body;
    uint64_t a, b;

    if (read_byte(s) != 0x12 || !read_package(s, &body))
        return false;
    int count = read_byte(&body);

    if (count < 1 || !read_integer(&body, &a) || a > 7)
        return false;
    b = a;
    if (count > 1 && (!read_integer(&body, &b) || b > 7))
        return false;
    *typa = a;
    *typb = b;
    return true;
}

/* Only visit complete terms. On an unknown operand abandon this list instead
 * of looking for opcode patterns inside a method body or opaque data. */
static bool find_s5(struct aml s, int depth, unsigned int nesting, uint8_t *typa, uint8_t *typb)
{
    struct region_args args = {0};

    while (s.pos < s.end) {
        struct aml body;
        int op = read_byte(&s);

        if (op == 0x5b)
            op = 0x5b00 | read_byte(&s);
        switch (op) {
        case 0x08: { /* Name */
            const uint8_t *start = s.pos;
            const uint8_t *path;
            int level = read_name(&s, depth, &path);

            if (level < 0 || !path)
                return false;
            if (level == 1 && !memcmp(path, "_S5_", 4))
                return sleep_types(&s, typa, typb);
            bool local = path == start && level == depth + 1;

            if (!skip_named_data(&s, local ? path : NULL, &args))
                return false;
            break;
        }
        case 0x10: /* Scope */
        case 0x5b82: /* Device */
        case 0x5b85: { /* ThermalZone */
            if (!read_package(&s, &body))
                return false;
            int level = read_name(&body, depth, NULL);

            if (level >= 0 && nesting < AML_MAX_NESTING &&
                find_s5(body, level, nesting + 1, typa, typb))
                return true;
            break;
        }
        case 0x06: /* Alias */
            if (read_name(&s, depth, NULL) < 0 || read_name(&s, depth, NULL) < 0)
                return false;
            break;
        case 0x15: /* External */
        case 0x5b01: /* Mutex */
        case 0x5b02: /* Event */
            if (read_name(&s, depth, NULL) < 0)
                return false;
            if (op == 0x15 && !take(&s, 2)) /* ObjectType, ArgumentCount */
                return false;
            if (op == 0x5b01 && !take(&s, 1)) /* SyncFlags */
                return false;
            break;
        case 0x5b80: /* OperationRegion */
            if (read_name(&s, depth, NULL) < 0 || read_byte(&s) < 0 ||
                !skip_region_arg(&s, &args) || !skip_region_arg(&s, &args))
                return false;
            break;
        case 0x14: /* Method */
        case 0xa0: /* If */
        case 0xa1: /* Else */
        case 0xa2: /* While */
        case 0x5b81: /* Field */
        case 0x5b83: /* Processor */
        case 0x5b84: /* PowerResource */
        case 0x5b86: /* IndexField */
        case 0x5b87: /* BankField */
            if (!read_package(&s, &body))
                return false;
            break;
        case 0xa3: /* Noop */
            break;
        default:
            return false;
        }
    }
    return false;
}

bool x86_aml_find_s5(const uint8_t *aml, size_t size, uint8_t *typa, uint8_t *typb)
{
    return find_s5((struct aml){aml, aml + size}, 0, 0, typa, typb);
}
