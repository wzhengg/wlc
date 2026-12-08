#include <sys/mman.h>
#include <unistd.h>

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// TODO: Improve error-handling situation.
// TODO: Keep track of line and column number in lexer.
// TODO: Store chardata in syntax tree.
// TODO: Handle comments.
// TODO: Validate with DTD?

#define assert(c) \
    do { \
        if (!(c)) { \
            *(int *)0 = 0; \
        } \
    } while (0)

#define between(v, a, b) ((a) <= (v) && (v) <= (b))

#define KiB(n) ((n) << 10)
#define MiB(n) ((n) << 20)
#define GiB(n) ((n) << 30)

static void fatalf(const char *restrict fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
    exit(1);
}

typedef struct {
    uint8_t *buf;
    uint64_t len;
    uint64_t off;
} Arena;

void arena_init(Arena *arena, uint8_t *buf, uint64_t len)
{
    arena->buf = buf;
    arena->len = len;
    arena->off = 0;
}

void *arena_alloc_align(Arena *arena, uint64_t size, uint64_t align)
{
    assert(align != 0 && (align & (align-1)) == 0);

    uintptr_t base = (uintptr_t)arena->buf;
    uintptr_t cur = base + arena->off;
    uintptr_t off = ((cur+align-1) & ~(align-1)) - base;

    if (off+size > arena->len)
        fatalf("out of memory\n");

    void *ptr = arena->buf + off;
    arena->off += size;
    return memset(ptr, 0, size);
}

#define arena_alloc(arena, n, T) (T *)arena_alloc_align(arena, (n)*sizeof(T), __alignof__(T))

typedef struct {
    uint8_t *data;
    uint64_t size;
} String;

static String string(uint8_t *data, uint64_t size)
{
    return (String){.data = data, .size = size};
}

static int str_eq(String a, String b)
{
	return a.size == b.size && !memcmp(a.data, b.data, a.size);
}

#define STR_FMT     "%.*s"
#define STR_ARGS(s) (int)(s).size, (s).data
// TODO: Remove cast?
#define STR_LIT(s)  string((uint8_t *)(s), sizeof(s)-1)

typedef struct {
    uint32_t value;
    uint32_t size;
} Codepoint;

Codepoint decode_utf8(uint8_t *str, uint64_t max_size)
{
    static uint8_t utf8_class[] = {
        1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
        0, 0, 0, 0, 0, 0, 0, 0, 2, 2, 2, 2, 3, 3, 4, 5
    };

    Codepoint point = {
        .value = ~(uint32_t)0,
        .size = 1
    };

    uint8_t size = utf8_class[str[0] >> 3];

    switch (size) {
    case 1:
        point.value = str[0];
        point.size = size;
        break;
    case 2:
        if (size <= max_size && utf8_class[str[1] >> 3] == 0) {
            point.value = (str[0] & 0x1f) << 6;
            point.value |= str[1] & 0x3f;
            point.size = size;
        }
        break;
    case 3:
        if (size <= max_size && utf8_class[str[1] >> 3] == 0 && utf8_class[str[2] >> 3] == 0) {
            point.value = (str[0] & 0xf) << 12;
            point.value |= (str[1] & 0x3f) << 6;
            point.value |= str[2] & 0x3f;
            point.size = size;
        }
        break;
    case 4:
        if (size <= max_size && utf8_class[str[1] >> 3] == 0 && utf8_class[str[2] >> 3] == 0 && utf8_class[str[3] >> 3] == 0) {
            point.value = (str[0] & 0x7) << 18;
            point.value |= (str[1] & 0x3f) << 12;
            point.value |= (str[2] & 0x3f) << 6;
            point.value |= str[3] & 0x3f;
            point.size = size;
        }
        break;
    }

    return point;
}

typedef struct Attribute Attribute;
struct Attribute {
    Attribute *child[4];
    String key;
    String val;
};

static uint64_t hash(String s)
{
    uint64_t h = 0x100;
    for (uint64_t i = 0; i < s.size; ++i) {
        h ^= s.data[i];
        h *= 1111111111111111111u;
    }
    return h;
}

// Taken from https://nullprogram.com/blog/2023/09/30/
// I like this hashmap implementation because maps are
// short-lived and deleting keys is not a requirement.
static String *attr_get(Attribute **a, String key, Arena *arena)
{
    for (uint64_t h = hash(key); *a; h <<= 2) {
        if (str_eq(key, (*a)->key))
            return &(*a)->val;
        a = &(*a)->child[h>>62];
    }
    if (!arena)
        return 0;
    *a = arena_alloc(arena, 1, Attribute);
    (*a)->key = key;
    return &(*a)->val;
}

typedef struct Element Element;
typedef struct {
    Element *head;
    Element *tail;
} ElementList;

#define sll_pushback(head, tail, node) \
    do { \
        if (!(head)) { \
            (head) = (tail) = (node); \
        } else { \
            (tail)->next = (node); \
            (tail) = (node); \
        } \
    } while (0)

struct Element {
    String name;
    Attribute *attrs;

    ElementList children;
    Element *next;
};

typedef enum {
    TOKEN_ERR,
    TOKEN_EQ,      // =
    TOKEN_LT,      // <
    TOKEN_GT,      // >
    TOKEN_LTQ,     // <?
    TOKEN_QGT,     // ?>
    TOKEN_LTS,     // </
    TOKEN_SGT,     // />
    TOKEN_LTBHH,   // <!--
    TOKEN_HHGT,    // -->
    TOKEN_QUOT,    // "
    TOKEN_APOS,    // '
    TOKEN_WS,      // ' ', '\t', '\r', '\n'
    TOKEN_NAME,
    TOKEN_ATTRVAL,
    TOKEN_EOF,
} TokenType;

typedef struct {
    TokenType type;
    String    str;
} Token;

static inline Token token_new(TokenType type, uint8_t *str, uint64_t size)
{
    String lit = {.data = str, .size = size};
    Token token = {.type = type, .str = lit};
    return token;
}

typedef struct {
    uint8_t *buf;
    uint32_t buf_len;
    uint32_t pos;
} Lexer;

typedef struct {
    Lexer lexer;
} Parser;

static inline int is_legal_char(Codepoint p)
{
    uint32_t v = p.value;
    return v == '\t' || v == '\n' || v == '\r' ||
        between(v, 0x20, 0xD7FF) || between(v, 0xE000, 0xFFFD) || between(v, 0x10000, 0x10FFFF);
}

static inline int is_whitespace(Codepoint p)
{
    return p.value == ' ' || p.value == '\t' || p.value == '\r' || p.value == '\n';
}

static inline int is_digit(Codepoint p)
{
    return between(p.value, '0', '9');
}

static inline int is_name_start_char(Codepoint p)
{
    uint32_t v = p.value;
    return v == ':' || v == '_' ||
        between(v, 'A', 'Z') || between(v, 'a', 'z') ||
        between(v, 0xC0, 0xD6) || between(v, 0xD8, 0xF6) ||
        between(v, 0xF8, 0x2FF) || between(v, 0x370, 0x37D) ||
        between(v, 0x37F, 0x1FFF) || between(v, 0x200C, 0x200D) ||
        between(v, 0x2070, 0x218F) || between(v, 0x2C00, 0x2FEF) ||
        between(v, 0x3001, 0xD7FF) || between(v, 0xF900, 0xFDCF) ||
        between(v, 0xFDF0, 0xFFFD) || between(v, 0x10000, 0xEFFFF);
}

static inline int is_name_char(Codepoint p)
{
    uint32_t v = p.value;
    return is_name_start_char(p) || is_digit(p) || v == '-' || v == '.' ||
        v == 0xB7 || between(v, 0x300, 0x36F) || between(v, 0x203F, 0x2040);
}

static void lexer_init(Lexer *l, uint8_t *buf, uint32_t len)
{
    l->buf = buf;
    l->buf_len = len;
    l->pos = 0;
}

static int lexer_eof(Lexer *l)
{
    return l->pos >= l->buf_len;
}

static Codepoint lexer_peek_char(Lexer *l)
{
    assert(!lexer_eof(l));
    return decode_utf8(l->buf+l->pos, l->buf_len-l->pos);
}

static Codepoint lexer_consume_char(Lexer *l)
{
    Codepoint point = lexer_peek_char(l);
    l->pos += point.size;
    return point;
}

// Assume name start char has been consumed.
static Token lexer_consume_name_token(Lexer *l, uint32_t pos_start)
{
    while (!lexer_eof(l)) {
        Codepoint next = lexer_peek_char(l);
        if (!is_name_char(next))
            break;
        lexer_consume_char(l);
    }

    return token_new(TOKEN_NAME, l->buf+pos_start, l->pos-pos_start);
}

// Assume start delimiter has already been consumed.
static Token lexer_consume_attr_value(Lexer *l, uint32_t start, uint8_t delim)
{
    while (!lexer_eof(l)) {
        Codepoint ch = lexer_peek_char(l);
        if (!is_legal_char(ch) || ch.value == '<' || ch.value == '&')
            return token_new(TOKEN_ERR, 0, 0);
        if (lexer_consume_char(l).value == delim)
            break;
    }

    uint64_t size = l->pos - start;
    if (size >= 2 && l->buf[start+size-1] == delim)
        return token_new(TOKEN_ATTRVAL, l->buf+start+1, size-2);

    return token_new(TOKEN_ERR, 0, 0);
}

static void lexer_skip_whitespace(Lexer *l)
{
    while (!lexer_eof(l)) {
        Codepoint next = lexer_peek_char(l);
        if (!is_whitespace(next))
            break;
        lexer_consume_char(l);
    }
}

static Token lexer_consume_token(Lexer *l)
{
    if (lexer_eof(l)) {
        return token_new(TOKEN_EOF, 0, 0);
    }

    Token token = {.type = TOKEN_ERR};
    uint32_t pos_start = l->pos;
    Codepoint ch, next;

    ch = lexer_consume_char(l);
    switch (ch.value) {
    case '=':
        token = token_new(TOKEN_EQ, l->buf+pos_start, ch.size);
        break;
    case '<':
        if (!lexer_eof(l)) {
            next = lexer_peek_char(l);
            if (next.value == '?') {
                lexer_consume_char(l);
                token = token_new(TOKEN_LTQ, l->buf+pos_start, l->pos-pos_start);
                break;
            } else if (next.value == '/') {
                lexer_consume_char(l);
                token = token_new(TOKEN_LTS, l->buf+pos_start, l->pos-pos_start);
                break;
            }
        }
        token = token_new(TOKEN_LT, l->buf+pos_start, ch.size);
        break;
    case '>':
        token = token_new(TOKEN_GT, l->buf+pos_start, ch.size);
        break;
    case '?':
        if (!lexer_eof(l)) {
            next = lexer_peek_char(l);
            if (next.value == '>') {
                lexer_consume_char(l);
                token = token_new(TOKEN_QGT, l->buf+pos_start, l->pos-pos_start);
            }
        }
        break;
    case '/':
        if (!lexer_eof(l)) {
            next = lexer_peek_char(l);
            if (next.value == '>') {
                lexer_consume_char(l);
                token = token_new(TOKEN_SGT, l->buf+pos_start, l->pos-pos_start);
            }
        }
        break;
    case '"':
    case '\'':
        token = lexer_consume_attr_value(l, pos_start, ch.value);
        break;
    default:
        if (is_name_start_char(ch)) {
            token = lexer_consume_name_token(l, pos_start);
        } else if (is_whitespace(ch)) {
            token = token_new(TOKEN_WS, l->buf+pos_start, ch.size);
        }
        break;
    }

    return token;
}

// All text that is not markup is character data.
static String lexer_consume_chardata(Lexer *l, uint32_t start)
{
    // TODO: Handle CDATA close delimiter.

    while (!lexer_eof(l)) {
        Codepoint ch = lexer_peek_char(l);
        if (!is_legal_char(ch) || ch.value == '<' || ch.value == '&')
            break;
        lexer_consume_char(l);
    }

    return string(l->buf+start, l->pos-start);
}

// Assumes '<' has already been consumed.
static Element *parser_parse_element(Parser *p, Arena *arena)
{
    Token token;

    token = lexer_consume_token(&p->lexer);
    if (token.type != TOKEN_NAME) {
        return 0;
    }

    Element *elem = arena_alloc(arena, 1, Element);
    elem->name = token.str;

    while (1) {
        lexer_skip_whitespace(&p->lexer);
        token = lexer_consume_token(&p->lexer);
        if (token.type != TOKEN_NAME) {
            break;
        }

        String name = token.str;

        lexer_skip_whitespace(&p->lexer);
        token = lexer_consume_token(&p->lexer);
        assert(token.type == TOKEN_EQ);

        lexer_skip_whitespace(&p->lexer);
        token = lexer_consume_token(&p->lexer);
        assert(token.type == TOKEN_ATTRVAL);

        String value = token.str;

        *attr_get(&elem->attrs, name, arena) = value;
    };

    switch (token.type) {
    case TOKEN_SGT:
        return elem;
    case TOKEN_GT:
        while (1) {
            // TODO: Whitespace handling. Right now, leading character data
            // whitespace isn't preserved.
            uint32_t start = p->lexer.pos;
            lexer_skip_whitespace(&p->lexer);
            token = lexer_consume_token(&p->lexer);
            if (token.type == TOKEN_LTS) {
                break;
            } else if (token.type == TOKEN_LT) {
                // TODO: Build tree.
                Element *child = parser_parse_element(p, arena);
                if (child) {
                    sll_pushback(elem->children.head, elem->children.tail, child);
                }
            } else if (token.type == TOKEN_LTBHH) {
                // TODO: Handle comments.
            } else {
                // Assume character data for now.
                lexer_consume_chardata(&p->lexer, start);
            }
            // TODO: Handle other non character data.
        };
        token = lexer_consume_token(&p->lexer);
        assert(token.type == TOKEN_NAME && str_eq(token.str, elem->name));
        lexer_skip_whitespace(&p->lexer);
        token = lexer_consume_token(&p->lexer);
        assert(token.type == TOKEN_GT);
        return elem;
    default:
        return 0;
    }
}

static Element *parser_parse(Parser *p, Arena *arena)
{
    Token token;

    token = lexer_consume_token(&p->lexer);
    if (token.type != TOKEN_LTQ) {
        fatalf("expected '<?'\n");
    }

    token = lexer_consume_token(&p->lexer);
    if (token.type != TOKEN_NAME || !str_eq(token.str, STR_LIT("xml"))) {
        fatalf("expected 'xml'\n");
    }

    lexer_skip_whitespace(&p->lexer);
    token = lexer_consume_token(&p->lexer);
    if (token.type != TOKEN_NAME || !str_eq(token.str, STR_LIT("version"))) {
        fatalf("expected 'version'\n");
    }

    lexer_skip_whitespace(&p->lexer);
    token = lexer_consume_token(&p->lexer);
    if (token.type != TOKEN_EQ) {
        fatalf("expected '='\n");
    }

    lexer_skip_whitespace(&p->lexer);
    token = lexer_consume_token(&p->lexer);
    if (token.type != TOKEN_ATTRVAL || !str_eq(token.str, STR_LIT("1.0"))) {
        fatalf("expected \"1.0\"\n");
    }

    lexer_skip_whitespace(&p->lexer);
    token = lexer_consume_token(&p->lexer);
    if (token.type != TOKEN_NAME || !str_eq(token.str, STR_LIT("encoding"))) {
        fatalf("expected 'encoding'\n");
    }

    lexer_skip_whitespace(&p->lexer);
    token = lexer_consume_token(&p->lexer);
    if (token.type != TOKEN_EQ) {
        fatalf("expected '='\n");
    }

    lexer_skip_whitespace(&p->lexer);
    token = lexer_consume_token(&p->lexer);
    if (token.type != TOKEN_ATTRVAL || !str_eq(token.str, STR_LIT("UTF-8"))) {
        fatalf("expected \"UTF-8\"\n");
    }

    lexer_skip_whitespace(&p->lexer);
    token = lexer_consume_token(&p->lexer);
    if (token.type != TOKEN_QGT) {
        fatalf("expected '?>'\n");
    }

    lexer_skip_whitespace(&p->lexer);
    token = lexer_consume_token(&p->lexer);
    if (token.type != TOKEN_LT) {
        fatalf("expected '<'\n");
    }
    Element *root = parser_parse_element(p, arena);
    if (!root) {
        fatalf("expected root element\n");
    }

    return root;
}

static void generate_event_listeners(Element *interface)
{
    Element *e;

    String *interface_name = attr_get(&interface->attrs, STR_LIT("name"), 0);

    fprintf(stdout, "struct %.*s_listener {\n", STR_ARGS(*interface_name));

    for (e = interface->children.head; e; e = e->next) {
        if (str_eq(e->name, STR_LIT("event"))) {
            String *event_name = attr_get(&e->attrs, STR_LIT("name"), 0);
            fprintf(stdout, "\tvoid (*"STR_FMT")(", STR_ARGS(*event_name));

            int arg_count = 0;
            for (Element *ee = e->children.head; ee; ee = ee->next) {
                if (str_eq(ee->name, STR_LIT("arg"))) {
                    arg_count++;
                }
            }

            for (Element *ee = e->children.head; ee; ee = ee->next) {
                if (str_eq(ee->name, STR_LIT("arg"))) {
                    String *arg_type = attr_get(&ee->attrs, STR_LIT("type"), 0);
                    fprintf(stdout, "%.*s ", STR_ARGS(*arg_type));

                    String *arg_name = attr_get(&ee->attrs, STR_LIT("name"), 0);
                    fprintf(stdout, "%.*s", STR_ARGS(*arg_name));

                    if (--arg_count) {
                        fprintf(stdout, ", ");
                    }
                }
            }

            fprintf(stdout, ");\n");
        }
    }

    fprintf(stdout, "};\n");
}

static void generate_event_dispatch_functions(Element *interface)
{
    String *interface_name = attr_get(&interface->attrs, STR_LIT("name"), 0);

    fprintf(stdout, "void "STR_FMT"_dispatch(struct wl_object *object, uint16_t opcode, uint_8_t *body, uint16_t size)\n"
            "{\n", STR_ARGS(*interface_name));

    fprintf(stdout, "\tstruct wl_"STR_FMT"_listener *listener = object->listener;\n", STR_ARGS(interface->name));
    fprintf(stdout, "\n");
    fprintf(stdout, "\tswitch (opcode) {\n");

    int op = 0;
    for (Element *e = interface->children.head; e; e = e->next) {
        if (str_eq(e->name, STR_LIT("event"))) {
            String *event_name = attr_get(&e->attrs, STR_LIT("name"), 0);
            fprintf(stdout, "\tcase %d: { // "STR_FMT"\n", op++, STR_ARGS(*event_name));

            int arg_count = 0;
            for (Element *a = e->children.head; a; a = a->next) {
                if (str_eq(a->name, STR_LIT("arg")))
                    arg_count++;
            }

            for (Element *a = e->children.head; a; a = a->next) {
                if (str_eq(a->name, STR_LIT("arg"))) {
                    String *arg_type = attr_get(&a->attrs, STR_LIT("type"), 0);
                    String *arg_name = attr_get(&a->attrs, STR_LIT("name"), 0);
                    fprintf(stdout, "\t\t"STR_FMT" "STR_FMT";\n",
                            STR_ARGS(*arg_type), STR_ARGS(*arg_name));
                }
            }

            fprintf(stdout, "\t\tif (listener && listener->"STR_FMT")\n", STR_ARGS(*event_name));
            fprintf(stdout, "\t\t\tlistener->"STR_FMT"(", STR_ARGS(*event_name));
            for (Element *a = e->children.head; a; a = a->next) {
                if (str_eq(a->name, STR_LIT("arg"))) {
                    String *arg_name = attr_get(&a->attrs, STR_LIT("name"), 0);
                    fprintf(stdout, STR_FMT, STR_ARGS(*arg_name));
                    if (--arg_count > 0) fprintf(stdout, ", ");
                }
            }
            fprintf(stdout, ");\n");

			fprintf(stdout, "\t\tbreak;\n");
            fprintf(stdout, "\t}\n");
        }
    }

    fprintf(stdout, "\t}\n");
    fprintf(stdout, "}\n");
}

static void generate_add_event_listener_functions(Element *root)
{

	for (Element *e = root->children.head; e; e = e->next) {
		if (str_eq(e->name, STR_LIT("interface"))) {
			String *interface_name = attr_get(&e->attrs, STR_LIT("name"), 0);
			fprintf(stdout, "void "STR_FMT"_add_listener(struct "STR_FMT" *"STR_FMT", struct "STR_FMT"_listener *"STR_FMT"_listener)\n",
					STR_ARGS(*interface_name), STR_ARGS(*interface_name), STR_ARGS(*interface_name), STR_ARGS(*interface_name), STR_ARGS(*interface_name));
			fprintf(stdout, "{\n");
			fprintf(stdout, "\tstruct wl_object *wl_object = (struct wl_object *)"STR_FMT";\n", STR_ARGS(*interface_name));
			fprintf(stdout, "\twl_object->listener = "STR_FMT"_listener;\n", STR_ARGS(*interface_name));
			fprintf(stdout, "}\n");
		}
	}
}

static void generate_header(Element *root)
{
    Element *e;

	fprintf(stdout,
			"#define int int32_t\n"
			"#define uint uint32_t\n"
			"#define string char *\n"
			"#define object wl_object *\n");

    for (e = root->children.head; e; e = e->next) {
        if (str_eq(e->name, STR_LIT("interface"))) {
            String *interface_name = attr_get(&e->attrs, STR_LIT("name"), 0);
            fprintf(stdout, "struct "STR_FMT";\n", STR_ARGS(*interface_name));
        }
    }

    fprintf(stdout, "\n");

    for (e = root->children.head; e; e = e->next) {
        if (str_eq(e->name, STR_LIT("interface"))) {
            generate_event_listeners(e);
        }
    }

    fprintf(stdout, "\n");

    for (e = root->children.head; e; e = e->next) {
        if (str_eq(e->name, STR_LIT("interface"))) {
            generate_event_dispatch_functions(e);
        }
    }

	fprintf(stdout, "\n");

	generate_add_event_listener_functions(root);

	fprintf(stdout,
			"#undef int\n"
			"#undef uint\n"
			"#undef string\n"
			"#undef object\n");
}

int main(int argc, char **argv)
{
    uint64_t memsize = MiB(4);
    void *mem = mmap(0, memsize, PROT_READ|PROT_WRITE, MAP_ANONYMOUS|MAP_PRIVATE, -1, 0);
    if (mem == MAP_FAILED) {
        fatalf("scanner: mmap failed\n");
    }

    Arena arena;
    arena_init(&arena, mem, memsize);

    uint32_t bufsize = KiB(200);
    uint8_t *buf = arena_alloc_align(&arena, bufsize, 1);

    ssize_t n = read(STDIN_FILENO, buf, bufsize);
    if (n < 0) {
        munmap(mem, memsize);
        fatalf("scanner: read failed\n");
    }

    Parser parser;
    lexer_init(&parser.lexer, buf, n);

    Element *root = parser_parse(&parser, &arena);
    generate_header(root);

    munmap(mem, memsize);

    return 0;
}
