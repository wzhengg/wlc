#include "base.h"

#include <sys/mman.h>
#include <unistd.h>

#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>

// TODO: Improve error-handling situation.
// TODO: Keep track of line and column number in lexer.
// TODO: Store chardata in syntax tree.
// TODO: Handle comments.
// TODO: Validate with DTD?

#define STR_FMT     "%.*s"
#define STR_ARGS(s) (int)(s).size, (s).data
#define STR_LIT(s)  ((String8){.data = (s), .size = sizeof(s)-1})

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
	String8   str;
} Token;

typedef struct {
	uint8_t *buf;
	uint32_t buf_len;
	uint32_t pos;
} Lexer;

typedef struct {
	Lexer lexer;
} Parser;

typedef struct Attr Attr;
struct Attr {
	Attr *child[4];
	String8 key;
	String8 val;
};

typedef struct Element Element;
typedef struct {
	Element *head;
	Element *tail;
} ElementList;

struct Element {
	String8 name;
	Attr *attrs;

	ElementList children;
	Element *next;
};

#define sll_pushback(head, tail, node) \
	do { \
		if (!(head)) { \
			(head) = (tail) = (node); \
		} else { \
			(tail)->next = (node); \
			(tail) = (node); \
		} \
	} while (0)

static void fatalf(const char *restrict fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	vfprintf(stderr, fmt, args);
	va_end(args);
	exit(1);
}

static uint64_t hash(String8 s)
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
static String8 *upsert(Attr **a, String8 key, Arena *arena)
{
	for (uint64_t h = hash(key); *a; h <<= 2) {
		if (str8_eq(key, (*a)->key))
			return &(*a)->val;
		a = &(*a)->child[h>>62];
	}
	if (!arena)
		return 0;
	*a = arena_alloc(arena, 1, Attr);
	(*a)->key = key;
	return &(*a)->val;
}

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

static inline Token token_new(TokenType type, uint8_t *str, uint64_t size)
{
	String8 lit = {.data=str, .size=size};
	Token token = {.type=type, .str=lit};
	return token;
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
		Codepoint next = lexer_peek_char(l);
		if (!is_legal_char(next) || next.value == '<' || next.value == '&')
			return token_new(TOKEN_ERR, 0, 0);
		if (lexer_consume_char(l).value == delim)
			break;
	}

	String8 lit = str8(l->buf+start, l->pos-start);
	if (lit.size >= 2 && lit.data[lit.size-1] == delim)
		return token_new(TOKEN_ATTRVAL, l->buf+start, l->pos-start);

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
static String8 lexer_consume_chardata(Lexer *l, uint32_t start)
{
	// TODO: Handle CDATA close delimiter.

	while (!lexer_eof(l)) {
		Codepoint ch = lexer_peek_char(l);
		if (!is_legal_char(ch) || ch.value == '<' || ch.value == '&')
			break;
		lexer_consume_char(l);
	}

	return str8(l->buf+start, l->pos-start);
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

		String8 name = token.str;

		lexer_skip_whitespace(&p->lexer);
		token = lexer_consume_token(&p->lexer);
		assert(token.type == TOKEN_EQ);

		lexer_skip_whitespace(&p->lexer);
		token = lexer_consume_token(&p->lexer);
		assert(token.type == TOKEN_ATTRVAL);

		String8 value = token.str;

		*upsert(&elem->attrs, name, arena) = value;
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
		assert(token.type == TOKEN_NAME && str8_eq(token.str, elem->name));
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
	if (token.type != TOKEN_NAME || !str8_eq(token.str, str8_lit("xml"))) {
		fatalf("expected 'xml'\n");
	}

	lexer_skip_whitespace(&p->lexer);
	token = lexer_consume_token(&p->lexer);
	if (token.type != TOKEN_NAME || !str8_eq(token.str, str8_lit("version"))) {
		fatalf("expected 'version'\n");
	}

	lexer_skip_whitespace(&p->lexer);
	token = lexer_consume_token(&p->lexer);
	if (token.type != TOKEN_EQ) {
		fatalf("expected '='\n");
	}

	lexer_skip_whitespace(&p->lexer);
	token = lexer_consume_token(&p->lexer);
	if (token.type != TOKEN_ATTRVAL || !str8_eq(token.str, str8_lit("\"1.0\""))) {
		fatalf("expected \"1.0\"\n");
	}

	lexer_skip_whitespace(&p->lexer);
	token = lexer_consume_token(&p->lexer);
	if (token.type != TOKEN_NAME || !str8_eq(token.str, str8_lit("encoding"))) {
		fatalf("expected 'encoding'\n");
	}

	lexer_skip_whitespace(&p->lexer);
	token = lexer_consume_token(&p->lexer);
	if (token.type != TOKEN_EQ) {
		fatalf("expected '='\n");
	}

	lexer_skip_whitespace(&p->lexer);
	token = lexer_consume_token(&p->lexer);
	if (token.type != TOKEN_ATTRVAL || !str8_eq(token.str, str8_lit("\"UTF-8\""))) {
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

#if 0
static void treewalk(Element *e, s32 lvl)
{
	if (!e) return;

	for (s32 i = 0; i < lvl; ++i)
		printf("    ");
	printf("<%.*s", (int)e->name.size, e->name.data);
	for (uint32_t i = 0; i < e->attrs.len; ++i) {
		if (e->attrs.arr[i].name.data) {
			printf(" %.*s=%.*s",
					(int)e->attrs.arr[i].name.size, e->attrs.arr[i].name.data,
					(int)e->attrs.arr[i].value.size, e->attrs.arr[i].value.data);
		}
	}
	printf(">\n");

	for (Element *c = e->children.head; c; c = c->next) {
		treewalk(c, lvl+1);
	}

	for (s32 i = 0; i < lvl; ++i)
		printf("    ");
	printf("</%.*s>\n", (int)e->name.size, e->name.data);
}
#endif

static void generate_event_listeners(Element *interface)
{
	Element *e;
	String8 *val;

	val = upsert(&interface->attrs, str8_lit("name"), 0);
	String8 interface_name = str8_unquote(*val);

	fprintf(stdout, "struct %.*s_listener {\n", STR_ARGS(interface_name));

	for (e = interface->children.head; e; e = e->next) {
		if (str8_eq(e->name, str8_lit("event"))) {
			val = upsert(&e->attrs, str8_lit("name"), 0);
			String8 event_name = str8_unquote(*val);
			fprintf(stdout, "\tvoid (*"STR_FMT")(", STR_ARGS(event_name));

			int arg_count = 0;
			for (Element *ee = e->children.head; ee; ee = ee->next) {
				if (str8_eq(ee->name, str8_lit("arg"))) {
					arg_count++;
				}
			}

			for (Element *ee = e->children.head; ee; ee = ee->next) {
				if (str8_eq(ee->name, str8_lit("arg"))) {
					val = upsert(&ee->attrs, str8_lit("type"), 0);
					String8 arg_type = str8_unquote(*val);
					fprintf(stdout, "%.*s ", STR_ARGS(arg_type));

					val = upsert(&ee->attrs, str8_lit("name"), 0);
					String8 arg_name = str8_unquote(*val);
					fprintf(stdout, "%.*s", STR_ARGS(arg_name));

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
	String8 *interface_name = upsert(&interface->attrs, str8_lit("name"), 0);
	*interface_name = str8_unquote(*interface_name);

	fprintf(stdout, "void wl_"STR_FMT"_dispatch(struct wl_object *object, uint16_t opcode, uint_8_t *body, uint16_t size)\n"
			"{\n", STR_ARGS(*interface_name));

	fprintf(stdout, "\tstruct wl_"STR_FMT"_listener *listener = object->listener;\n",
			STR_ARGS(interface->name));
	fprintf(stdout, "\n");
	fprintf(stdout, "\tswitch (opcode) {\n");

	int op = 0;
	for (Element *e = interface->children.head; e; e = e->next) {
		if (str8_eq(e->name, str8_lit("event"))) {
			String8 *event_name = upsert(&e->attrs, str8_lit("name"), 0);
			*event_name = str8_unquote(*event_name);
			fprintf(stdout, "\tcase %d: // "STR_FMT"\n", op++, STR_ARGS(*event_name));
			fprintf(stdout, "\t{\n");

			for (Element *a = e->children.head; a; a = a->next) {
				if (str8_eq(a->name, str8_lit("arg"))) {
					String8 *arg_type = upsert(&a->attrs, str8_lit("type"), 0);
					*arg_type = str8_unquote(*arg_type);
					String8 *arg_name = upsert(&a->attrs, str8_lit("name"), 0);
					*arg_name = str8_unquote(*arg_name);
					fprintf(stdout, "\t\t"STR_FMT" "STR_FMT";\n",
							STR_ARGS(*arg_type), STR_ARGS(*arg_name));
				}
			}

			fprintf(stdout, "\t\tif (listener && listener->"STR_FMT")\n"
					"\t\t\tlistener->"STR_FMT"(object_id, code, message);\n",
					STR_ARGS(*event_name), STR_ARGS(*event_name));

			fprintf(stdout, "\t} break;\n");
		}
	}

	fprintf(stdout, "\t}\n");

	fprintf(stdout, "}\n");
}

static void generate_header(Element *root)
{
	Element *e;
	for (e = root->children.head; e; e = e->next) {
		if (str8_eq(e->name, str8_lit("interface"))) {
			String8 *attr = upsert(&e->attrs, str8_lit("name"), 0);
			String8 value = str8_unquote(*attr);
			fprintf(stdout, "struct %.*s;\n", STR_ARGS(value));
		}
	}

	fprintf(stdout, "\n");

	for (e = root->children.head; e; e = e->next) {
		if (str8_eq(e->name, str8_lit("interface"))) {
			generate_event_listeners(e);
		}
	}

	for (e = root->children.head; e; e = e->next) {
		if (str8_eq(e->name, str8_lit("interface"))) {
			generate_event_dispatch_functions(e);
		}
	}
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
	// treewalk(root, 0);

	// printf("\n");
	generate_header(root);

	munmap(mem, memsize);

	return 0;
}
