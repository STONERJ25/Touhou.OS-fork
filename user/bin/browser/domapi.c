/*
 * The natives of the DOM binding: what the JavaScript half (dom_prelude.h) cannot do without the engine. Each takes nodes as
 * explicit arguments (wrappers: host objects of one class whose opaque pointer is the engine's WebNode) and does one thing
 * with Hatate's API (web.h): walk the tree, read and change it, run selectors, read layout, read and set form state.
 *
 * Wrappers. A node gets its wrapper the first time a script sees it; the wrapper is pinned and remembered in the node's
 * user pointer (web_node_set_user), so a node has one wrapper for the page's life and expandos (el.onclick = f, el.foo = 1)
 * stay. Nodes are never freed while their document lives (the engine unlinks them, docs/WEB.md "Memory model"), and the
 * runtime dies with the document (script.c), so neither side ever points at something gone.
 *
 * The prototype a wrapper gets depends on the node (BRS_P_*): Document, Text, Comment, DocumentFragment, DocumentType, and for
 * elements HTMLInputElement, HTMLSelectElement, ... by tag, HTMLElement for the other HTML elements, Element for SVG and MathML.
 */
#include "scriptint.h"
#include "urls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

static const JSClassDef node_class = { .name = "Node" };

int brs_register_class(BrScript *s) { return js_class_register(s->rt, &node_class); }

static int proto_kind(WebNode *n) {
    switch (web_node_type(n)) {
    case WEB_NODE_DOCUMENT: return BRS_P_DOCUMENT;
    case WEB_NODE_DOCTYPE: return BRS_P_DOCTYPE;
    case WEB_NODE_TEXT: case WEB_NODE_CDATA: return BRS_P_TEXT;
    case WEB_NODE_COMMENT: return BRS_P_COMMENT;
    case WEB_NODE_FRAGMENT: return BRS_P_FRAGMENT;
    case WEB_NODE_ELEMENT: break;
    default: return BRS_P_NODE;
    }
    if (web_node_namespace(n) != WEB_NS_HTML) return BRS_P_ELEMENT;
    static const struct { const char *tag; int kind; } tags[] = {
        { "input", BRS_P_INPUT }, { "textarea", BRS_P_TEXTAREA }, { "select", BRS_P_SELECT }, { "option", BRS_P_OPTION },
        { "form", BRS_P_FORM }, { "a", BRS_P_ANCHOR }, { "img", BRS_P_IMAGE }, { "button", BRS_P_BUTTON }, { "script", BRS_P_SCRIPT },
        { "label", BRS_P_LABEL },
    };
    const char *name = web_node_name(n);
    for (size_t i = 0; i < sizeof tags / sizeof tags[0]; i++) if (!strcmp(name, tags[i].tag)) return tags[i].kind;
    return BRS_P_HTML;
}

JSValue brs_wrap(BrScript *s, WebNode *n) {
    if (!n) return JS_NULL;
    void *u = web_node_user(n);
    if (u) return (JSValue)(uintptr_t)u;
    JSValue o = js_new_host_object(s->ctx, s->node_class, s->protos[proto_kind(n)], n);
    if (o == JS_EXCEPTION) return o;
    js_pin(s->ctx, o);
    web_node_set_user(n, (void *)(uintptr_t)o);
    return o;
}

WebNode *brs_unwrap(BrScript *s, JSValue v) {
    WebNode *n = js_host_opaque(v, s->node_class);
    return n && s->doc && web_node_doc(n) == s->doc ? n : NULL;
}

/* ---------------------------------------------------------------- helpers */

#define NATIVE(name) static JSValue n_##name(JSContext *ctx, JSValue this_val, int argc, const JSValue *argv, void *data)
#define S ((BrScript *)data)
#define UNUSED (void)this_val; (void)argc
#define NODE(var, i)                                                                                         \
    WebNode *var = brs_unwrap(S, argv[i]);                                                                   \
    if (!var) return js_throw_error(ctx, JS_TYPE_ERROR, "argument %d is not a node of this document", (i) + 1)
#define STR(var, i)                                                                                          \
    size_t var##_len = 0;                                                                                    \
    char *var = js_to_utf8(ctx, argv[i], &var##_len);                                                        \
    if (!var) return JS_EXCEPTION

static JSValue str_or_null(JSContext *ctx, const char *s) { return s ? js_string(ctx, s, (size_t)-1) : JS_NULL; }

/* an engine string (web_free) as a JS string */
static JSValue take_str(BrScript *s, JSContext *ctx, char *t, size_t len) {
    if (!t) return js_string(ctx, "", 0);
    JSValue v = js_string(ctx, t, len);
    web_free(s->doc, t);
    return v;
}

/* an engine node array (web_free) as a JS array of wrappers */
static JSValue node_array(BrScript *s, JSContext *ctx, WebNode **v, int n) {
    JSValue a = js_new_array(ctx, 0);
    for (int i = 0; a != JS_EXCEPTION && i < n; i++) {
        JSValue w = brs_wrap(s, v[i]);
        if (w == JS_EXCEPTION || js_set_index(ctx, a, (uint32_t)i, w) < 0) a = JS_EXCEPTION;
    }
    if (v) web_free(s->doc, v);
    return a;
}

static bool layout(BrScript *s) {
    if (!s->doc || !s->p) return false;
    web_doc_layout(s->doc, s->c->vw, s->c->vh);
    return true;
}

static int num_arg(JSContext *ctx, JSValue v, double *out) { return js_to_number(ctx, v, out); }

/* ---------------------------------------------------------------- the tree */

/* the prototypes of the wrappers (BRS_P_* order); the prelude calls it before it touches any node */
NATIVE(setProtos) {
    UNUSED;
    if (js_array_length(ctx, argv[0]) != BRS_P_COUNT) return js_throw_error(ctx, JS_TYPE_ERROR, "setProtos: %d prototypes are needed", BRS_P_COUNT);
    for (int i = 0; i < BRS_P_COUNT; i++) {
        JSValue p = js_get_index(ctx, argv[0], (uint32_t)i);
        if (!js_is_object(p)) return js_throw_error(ctx, JS_TYPE_ERROR, "setProtos: prototype %d is not an object", i);
        if (S->protos[i] != JS_UNDEFINED) js_unpin(ctx, S->protos[i]);
        S->protos[i] = p;
        js_pin(ctx, p);
    }
    return JS_UNDEFINED;
}

NATIVE(document) { UNUSED; (void)argv; return brs_wrap(S, web_doc_root(S->doc)); }
NATIVE(body) { UNUSED; (void)argv; return brs_wrap(S, web_doc_body(S->doc)); }
NATIVE(head) { UNUSED; (void)argv; return brs_wrap(S, web_doc_head(S->doc)); }
NATIVE(type) { UNUSED; NODE(n, 0); return js_int((int)web_node_type(n)); }
NATIVE(ns) { UNUSED; NODE(n, 0); return js_int((int)web_node_namespace(n)); }
NATIVE(name) { UNUSED; NODE(n, 0); return js_string(ctx, web_node_name(n), (size_t)-1); }
NATIVE(parent) { UNUSED; NODE(n, 0); return brs_wrap(S, web_node_parent(n)); }
NATIVE(first) { UNUSED; NODE(n, 0); return brs_wrap(S, web_node_first_child(n)); }
NATIVE(last) { UNUSED; NODE(n, 0); return brs_wrap(S, web_node_last_child(n)); }
NATIVE(next) { UNUSED; NODE(n, 0); return brs_wrap(S, web_node_next_sibling(n)); }
NATIVE(prev) { UNUSED; NODE(n, 0); return brs_wrap(S, web_node_prev_sibling(n)); }
NATIVE(content) { UNUSED; NODE(n, 0); return brs_wrap(S, web_template_content(n)); }

static JSValue kids(BrScript *s, JSContext *ctx, WebNode *n, bool elements) {
    JSValue a = js_new_array(ctx, 0);
    uint32_t i = 0;
    for (WebNode *k = web_node_first_child(n); k && a != JS_EXCEPTION; k = web_node_next_sibling(k)) {
        if (elements && web_node_type(k) != WEB_NODE_ELEMENT) continue;
        JSValue w = brs_wrap(s, k);
        if (w == JS_EXCEPTION || js_set_index(ctx, a, i++, w) < 0) a = JS_EXCEPTION;
    }
    return a;
}
NATIVE(kids) { UNUSED; NODE(n, 0); return kids(S, ctx, n, false); }
NATIVE(ekids) { UNUSED; NODE(n, 0); return kids(S, ctx, n, true); }

NATIVE(connected) {
    UNUSED;
    NODE(n, 0);
    WebNode *root = web_doc_root(S->doc);
    for (WebNode *k = n; k; k = web_node_parent(k)) if (k == root) return JS_TRUE;
    return JS_FALSE;
}

NATIVE(text) {
    UNUSED;
    NODE(n, 0);
    size_t len = 0;
    char *t = web_node_text_content(n, &len);
    return take_str(S, ctx, t, len);
}

NATIVE(setText) {
    UNUSED;
    NODE(n, 0);
    STR(t, 1);
    int rc = web_node_set_text_content(n, t, t_len);
    js_free_utf8(ctx, t);
    if (rc == WEB_E_NOMEM) return js_throw_error(ctx, JS_RANGE_ERROR, "the page is out of memory");
    return JS_UNDEFINED;
}

NATIVE(data) {
    UNUSED;
    NODE(n, 0);
    size_t len = 0;
    const char *d = web_node_data(n, &len);
    return d ? js_string(ctx, d, len) : JS_NULL;
}

NATIVE(setData) {
    UNUSED;
    NODE(n, 0);
    STR(t, 1);
    int rc = web_node_set_data(n, t, t_len);
    js_free_utf8(ctx, t);
    if (rc == WEB_E_NOMEM) return js_throw_error(ctx, JS_RANGE_ERROR, "the page is out of memory");
    return JS_UNDEFINED;
}

/* ---------------------------------------------------------------- attributes */

NATIVE(attr) {
    UNUSED;
    NODE(n, 0);
    STR(name, 1);
    const char *v = web_element_get_attr(n, name);
    js_free_utf8(ctx, name);
    return str_or_null(ctx, v);
}

static bool valid_name(const char *s) {
    if (!*s) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (*p <= ' ' || *p == '"' || *p == '\'' || *p == '>' || *p == '/' || *p == '=' || *p == '<' || *p == 127) return false;
    return true;
}

NATIVE(setAttr) {
    UNUSED;
    NODE(n, 0);
    STR(name, 1);
    char *v = js_to_utf8(ctx, argv[2], NULL);
    if (!v) { js_free_utf8(ctx, name); return JS_EXCEPTION; }
    JSValue r = JS_UNDEFINED;
    if (web_node_type(n) != WEB_NODE_ELEMENT) r = js_throw_error(ctx, JS_TYPE_ERROR, "only elements have attributes");
    else if (!valid_name(name)) r = js_throw_error(ctx, JS_ERROR, "InvalidCharacterError: \"%s\" is not a valid attribute name", name);
    else if (web_element_set_attr(n, name, v) == WEB_E_NOMEM) r = js_throw_error(ctx, JS_RANGE_ERROR, "the page is out of memory");
    js_free_utf8(ctx, name);
    js_free_utf8(ctx, v);
    return r;
}

NATIVE(rmAttr) {
    UNUSED;
    NODE(n, 0);
    STR(name, 1);
    web_element_remove_attr(n, name);
    js_free_utf8(ctx, name);
    return JS_UNDEFINED;
}

NATIVE(attrs) {
    UNUSED;
    NODE(n, 0);
    int cnt = web_element_attr_count(n);
    JSValue a = js_new_array(ctx, 0);
    for (int i = 0; i < cnt && a != JS_EXCEPTION; i++) {
        const char *name, *value;
        if (!web_element_attr_at(n, i, &name, &value)) break;
        JSValue pair = js_new_array(ctx, 0);
        if (pair == JS_EXCEPTION || js_set_index(ctx, pair, 0, js_string(ctx, name, (size_t)-1)) < 0 ||
            js_set_index(ctx, pair, 1, js_string(ctx, value, (size_t)-1)) < 0 || js_set_index(ctx, a, (uint32_t)i, pair) < 0) a = JS_EXCEPTION;
    }
    return a;
}

/* ---------------------------------------------------------------- making and moving nodes */

NATIVE(create) {
    UNUSED;
    STR(tag, 0);
    JSValue r;
    if (!valid_name(tag)) r = js_throw_error(ctx, JS_ERROR, "InvalidCharacterError: \"%s\" is not a valid element name", tag);
    else {
        WebNode *n = web_doc_create_element(S->doc, tag);
        r = n ? brs_wrap(S, n) : js_throw_error(ctx, JS_RANGE_ERROR, "the page is out of memory");
    }
    js_free_utf8(ctx, tag);
    return r;
}

NATIVE(createNS) {
    UNUSED;
    double ns;
    if (num_arg(ctx, argv[0], &ns) < 0) return JS_EXCEPTION;
    STR(tag, 1);
    JSValue r;
    if (!valid_name(tag)) r = js_throw_error(ctx, JS_ERROR, "InvalidCharacterError: \"%s\" is not a valid element name", tag);
    else {
        WebNode *n = web_doc_create_element_ns(S->doc, ns >= 0 && ns <= 3 ? (WebNamespace)(int)ns : WEB_NS_NONE, tag);
        r = n ? brs_wrap(S, n) : js_throw_error(ctx, JS_RANGE_ERROR, "the page is out of memory");
    }
    js_free_utf8(ctx, tag);
    return r;
}

NATIVE(createText) {
    UNUSED;
    STR(t, 0);
    WebNode *n = web_doc_create_text(S->doc, t, t_len);
    js_free_utf8(ctx, t);
    return n ? brs_wrap(S, n) : js_throw_error(ctx, JS_RANGE_ERROR, "the page is out of memory");
}

NATIVE(createComment) {
    UNUSED;
    STR(t, 0);
    WebNode *n = web_doc_create_comment(S->doc, t, t_len);
    js_free_utf8(ctx, t);
    return n ? brs_wrap(S, n) : js_throw_error(ctx, JS_RANGE_ERROR, "the page is out of memory");
}

NATIVE(createFragment) {
    UNUSED;
    (void)argv;
    WebNode *n = web_doc_create_fragment(S->doc);
    return n ? brs_wrap(S, n) : js_throw_error(ctx, JS_RANGE_ERROR, "the page is out of memory");
}

/* How deep a script may make the tree. The parser stops at 512 levels; the DOM API alone would let a script build a chain of a
 * million elements, and some of the engine's walks recurse (web_node_clone). Styles stop at 600 levels and boxes at 400 anyway. */
#define BRS_MAX_TREE_DEPTH 2048

static int depth_of(WebNode *n) {
    int d = 0;
    for (; n; n = web_node_parent(n)) d++;
    return d;
}

static int height_of(WebNode *root) {                 /* levels below and including root, walked without recursion */
    int h = 1, d = 1;
    WebNode *n = root;
    for (;;) {
        WebNode *k = web_node_first_child(n);
        if (k) { n = k; if (++d > h) h = d; continue; }
        while (n != root && !web_node_next_sibling(n)) { n = web_node_parent(n); d--; }
        if (n == root) return h;
        n = web_node_next_sibling(n);
    }
}

NATIVE(insert) {
    UNUSED;
    NODE(parent, 0);
    NODE(child, 1);
    WebNode *ref = js_is_null(argv[2]) || js_is_undefined(argv[2]) ? NULL : brs_unwrap(S, argv[2]);
    if (!ref && !js_is_null(argv[2]) && !js_is_undefined(argv[2])) return js_throw_error(ctx, JS_TYPE_ERROR, "the reference is not a node");
    if (ref && web_node_parent(ref) != parent) return js_throw_error(ctx, JS_ERROR, "NotFoundError: the node before which to insert is not a child of this node");
    int h = web_node_type(child) == WEB_NODE_FRAGMENT ? height_of(child) - 1 : web_node_first_child(child) ? height_of(child) : 1;
    if (depth_of(parent) + h > BRS_MAX_TREE_DEPTH)
        return js_throw_error(ctx, JS_ERROR, "HierarchyRequestError: the tree would be deeper than %d levels", BRS_MAX_TREE_DEPTH);
    if (web_node_insert_before(parent, child, ref) != WEB_OK)
        return js_throw_error(ctx, JS_ERROR, "HierarchyRequestError: the node cannot be inserted here");
    return argv[1];
}

NATIVE(remove) {
    UNUSED;
    NODE(parent, 0);
    NODE(child, 1);
    if (web_node_remove_child(parent, child) != WEB_OK) return js_throw_error(ctx, JS_ERROR, "NotFoundError: the node to be removed is not a child of this node");
    return argv[1];
}

NATIVE(clone) {
    UNUSED;
    NODE(n, 0);
    WebNode *c = web_node_clone(n, js_to_bool(ctx, argv[1]));
    return c ? brs_wrap(S, c) : js_throw_error(ctx, JS_RANGE_ERROR, "the page is out of memory");
}

NATIVE(html) {
    UNUSED;
    NODE(n, 0);
    size_t len = 0;
    char *t = js_to_bool(ctx, argv[1]) ? web_node_outer_html(n, &len) : web_node_inner_html(n, &len);
    return take_str(S, ctx, t, len);
}

NATIVE(setHtml) {
    UNUSED;
    NODE(n, 0);
    STR(t, 1);
    int rc = web_node_type(n) == WEB_NODE_ELEMENT ? web_node_set_inner_html(n, t, t_len) : WEB_E_ARG;
    js_free_utf8(ctx, t);
    if (rc == WEB_E_NOMEM) return js_throw_error(ctx, JS_RANGE_ERROR, "the page is out of memory");
    if (rc != WEB_OK) return js_throw_error(ctx, JS_TYPE_ERROR, "innerHTML can only be set on elements");
    WebNode *content = web_template_content(n);                         /* (a template's markup goes into its content) */
    if (depth_of(n) + height_of(content ? content : n) - 1 > BRS_MAX_TREE_DEPTH) {   /* review F13: N.insert's limit, which innerHTML
                                                                          * went around 512 levels at a time */
        web_node_set_inner_html(n, "", 0);
        return js_throw_error(ctx, JS_ERROR, "HierarchyRequestError: the tree would be deeper than %d levels", BRS_MAX_TREE_DEPTH);
    }
    return JS_UNDEFINED;
}

/* ---------------------------------------------------------------- finding nodes */

NATIVE(byId) {
    UNUSED;
    STR(id, 0);
    WebNode *n = web_doc_get_element_by_id(S->doc, id);
    js_free_utf8(ctx, id);
    return brs_wrap(S, n);
}

NATIVE(query) {
    UNUSED;
    NODE(root, 0);
    STR(sel, 1);
    int err = 0;
    WebNode *n = web_query_selector(root, sel, &err);
    JSValue r = err ? js_throw_error(ctx, JS_SYNTAX_ERROR, "\"%s\" is not a valid selector", sel) : brs_wrap(S, n);
    js_free_utf8(ctx, sel);
    return r;
}

NATIVE(queryAll) {
    UNUSED;
    NODE(root, 0);
    STR(sel, 1);
    int err = 0, count = 0;
    WebNode **v = web_query_selector_all(root, sel, &count, &err);
    JSValue r = err ? js_throw_error(ctx, JS_SYNTAX_ERROR, "\"%s\" is not a valid selector", sel) : node_array(S, ctx, v, count);
    js_free_utf8(ctx, sel);
    return r;
}

NATIVE(byTag) {
    UNUSED;
    NODE(root, 0);
    STR(tag, 1);
    int count = 0;
    WebNode **v = web_get_elements_by_tag(root, tag, &count);
    js_free_utf8(ctx, tag);
    return node_array(S, ctx, v, count);
}

NATIVE(byClass) {
    UNUSED;
    NODE(root, 0);
    STR(cls, 1);
    int count = 0;
    WebNode **v = web_get_elements_by_class(root, cls, &count);
    js_free_utf8(ctx, cls);
    return node_array(S, ctx, v, count);
}

NATIVE(matches) {
    UNUSED;
    NODE(n, 0);
    STR(sel, 1);
    int err = 0;
    bool closest = js_to_bool(ctx, argv[2]);
    JSValue r;
    if (closest) {
        WebNode *c = web_element_closest(n, sel, &err);
        r = err ? JS_EXCEPTION : brs_wrap(S, c);
    } else {
        bool m = web_element_matches(n, sel, &err);
        r = js_bool(m);
    }
    if (err) r = js_throw_error(ctx, JS_SYNTAX_ERROR, "\"%s\" is not a valid selector", sel);
    js_free_utf8(ctx, sel);
    return r;
}

NATIVE(contains) {
    UNUSED;
    NODE(a, 0);
    WebNode *b = brs_unwrap(S, argv[1]);
    return js_bool(b && web_node_contains(a, b));
}

NATIVE(compare) {
    UNUSED;
    NODE(a, 0);
    NODE(b, 1);
    return js_int(web_node_compare_position(a, b));
}

/* ---------------------------------------------------------------- style and layout */

NATIVE(styleGet) {
    UNUSED;
    NODE(n, 0);
    STR(prop, 1);
    char *v = web_node_type(n) == WEB_NODE_ELEMENT ? web_element_style_get(n, prop) : NULL;
    js_free_utf8(ctx, prop);
    return v ? take_str(S, ctx, v, strlen(v)) : js_string(ctx, "", 0);
}

NATIVE(styleSet) {
    UNUSED;
    NODE(n, 0);
    STR(prop, 1);
    char *v = js_is_null(argv[2]) || js_is_undefined(argv[2]) ? NULL : js_to_utf8(ctx, argv[2], NULL);
    if (!v && !js_is_null(argv[2]) && !js_is_undefined(argv[2])) { js_free_utf8(ctx, prop); return JS_EXCEPTION; }
    if (web_node_type(n) == WEB_NODE_ELEMENT) web_element_style_set(n, prop, v && *v ? v : NULL, js_to_bool(ctx, argv[3]));
    js_free_utf8(ctx, prop);
    if (v) js_free_utf8(ctx, v);
    return JS_UNDEFINED;
}

NATIVE(computed) {
    UNUSED;
    NODE(n, 0);
    STR(prop, 1);
    char *v = NULL;
    if (web_node_type(n) == WEB_NODE_ELEMENT && layout(S)) v = web_element_computed(n, prop);
    js_free_utf8(ctx, prop);
    return v ? take_str(S, ctx, v, strlen(v)) : js_string(ctx, "", 0);
}

static JSValue num_array(JSContext *ctx, const double *v, int n) {
    JSValue a = js_new_array(ctx, 0);
    for (int i = 0; i < n && a != JS_EXCEPTION; i++) if (js_set_index(ctx, a, (uint32_t)i, js_number(v[i])) < 0) a = JS_EXCEPTION;
    return a;
}

/* [x, y, width, height] of the border box relative to the viewport (getBoundingClientRect), null without a box */
NATIVE(rect) {
    UNUSED;
    NODE(n, 0);
    WebRect r;
    if (web_node_type(n) != WEB_NODE_ELEMENT || !layout(S) || !web_element_rect(n, &r)) return JS_NULL;
    double v[4] = { r.x / 64.0 - S->p->scroll_x, r.y / 64.0 - S->p->scroll_y, r.w / 64.0, r.h / 64.0 };
    return num_array(ctx, v, 4);
}

/* [viewport width, height, scroll x, y, content width, height] */
NATIVE(view) {
    UNUSED;
    (void)argv;
    int cw = 0, ch = 0;
    if (layout(S)) web_doc_content_size(S->doc, &cw, &ch);
    double v[6] = { S->c->vw, S->c->vh, S->p->scroll_x, S->p->scroll_y, cw, ch };
    return num_array(ctx, v, 6);
}

NATIVE(scrollTo) {
    UNUSED;
    double x, y;
    if (num_arg(ctx, argv[0], &x) < 0 || num_arg(ctx, argv[1], &y) < 0) return JS_EXCEPTION;
    if (!layout(S)) return JS_UNDEFINED;
    S->p->scroll_x = x == x ? (int)(x < -1e9 ? -1e9 : x > 1e9 ? 1e9 : x) : 0;
    S->p->scroll_y = y == y ? (int)(y < -1e9 ? -1e9 : y > 1e9 ? 1e9 : y) : 0;
    S->p->restore_y = -1;
    S->p->want_fragment = false;
    page_scroll_clamp(S->c, S->p);
    core_invalidate(S->c);
    return JS_UNDEFINED;
}

/* an element's own scrolling: [x, y, max x, max y] or null when it is no scroll container */
NATIVE(elScroll) {
    UNUSED;
    NODE(n, 0);
    int x, y, mx, my;
    if (!layout(S) || !web_element_scroll(n, &x, &y, &mx, &my)) return JS_NULL;
    double v[4] = { x, y, mx, my };
    return num_array(ctx, v, 4);
}

NATIVE(setElScroll) {
    UNUSED;
    NODE(n, 0);
    double x, y;
    if (num_arg(ctx, argv[1], &x) < 0 || num_arg(ctx, argv[2], &y) < 0) return JS_EXCEPTION;
    if (layout(S)) web_element_set_scroll(n, x == x ? (int)(x < -1e9 ? -1e9 : x > 1e9 ? 1e9 : x) : 0,   /* (never (int) of 1e300: review, smaller things) */
                                          y == y ? (int)(y < -1e9 ? -1e9 : y > 1e9 ? 1e9 : y) : 0);
    return JS_UNDEFINED;
}

NATIVE(hit) {
    UNUSED;
    double x, y;
    if (num_arg(ctx, argv[0], &x) < 0 || num_arg(ctx, argv[1], &y) < 0) return JS_EXCEPTION;
    WebHit h;
    if (!(x == x && y == y) || x < 0 || y < 0 || x >= S->c->vw || y >= S->c->vh || !layout(S)) return JS_NULL;
    if (!web_doc_hit_test(S->doc, (int)x + S->p->scroll_x, (int)y + S->p->scroll_y, &h)) return JS_NULL;
    return brs_wrap(S, h.element);
}

/* ---------------------------------------------------------------- forms */

NATIVE(value) { UNUSED; NODE(n, 0); return str_or_null(ctx, web_control_value(n)); }

NATIVE(setValue) {
    UNUSED;
    NODE(n, 0);
    STR(v, 1);
    web_control_set_value(n, v);
    if (S->p->focus == n) { S->p->caret = S->p->anchor = v_len; S->p->field_scroll = 0; }   /* the caret goes to the end, as browsers do */
    js_free_utf8(ctx, v);
    return JS_UNDEFINED;
}

NATIVE(checked) { UNUSED; NODE(n, 0); return js_bool(web_control_checked(n)); }
NATIVE(setChecked) { UNUSED; NODE(n, 0); web_control_set_checked(n, js_to_bool(ctx, argv[1])); return JS_UNDEFINED; }
NATIVE(selIndex) { UNUSED; NODE(n, 0); return js_int(web_select_index(n)); }

NATIVE(setSelIndex) {
    UNUSED;
    NODE(n, 0);
    double i;
    if (num_arg(ctx, argv[1], &i) < 0) return JS_EXCEPTION;
    web_select_set_index(n, i == i && i >= 0 && i < 1e6 ? (int)i : -1);
    return JS_UNDEFINED;
}

NATIVE(focus) {
    UNUSED;
    NODE(n, 0);
    BrPage *p = S->p;
    if (web_node_type(n) != WEB_NODE_ELEMENT || !layout(S)) return JS_UNDEFINED;
    if (field_is_text(n)) field_focus(S->c, p, n, false, 0, 0);
    else {
        if (p->focus) field_blur(S->c, p);
        web_doc_set_focus(S->doc, n);
        core_invalidate(S->c);
    }
    return JS_UNDEFINED;
}

NATIVE(blur) {
    UNUSED;
    NODE(n, 0);
    BrPage *p = S->p;
    if (p->focus == n) field_blur(S->c, p);
    else if (web_doc_focus(S->doc) == n) { web_doc_set_focus(S->doc, NULL); core_invalidate(S->c); }
    return JS_UNDEFINED;
}

NATIVE(active) {
    UNUSED;
    (void)argv;
    WebNode *f = S->p->focus ? S->p->focus : web_doc_focus(S->doc);
    return brs_wrap(S, f ? f : web_doc_body(S->doc));
}

/* the default action of a click on n (links, submit buttons, check boxes through labels, details): what happens after the
 * click event when nobody prevented it; a navigation it starts waits until the script has finished (core.c) */
NATIVE(activate) {
    UNUSED;
    NODE(n, 0);
    if (layout(S)) core_activate(S->c, S->p, n);
    return JS_UNDEFINED;
}

NATIVE(submit) {
    UNUSED;
    NODE(n, 0);
    WebAction a = web_form_submit(S->doc, n);
    core_action(S->c, S->p, &a, false);
    return JS_UNDEFINED;
}

/* ---------------------------------------------------------------- the document */

NATIVE(write) {
    UNUSED;
    STR(t, 0);
    int rc = web_doc_write(S->doc, t, t_len);
    js_free_utf8(ctx, t);
    if (rc == WEB_E_NOMEM) return js_throw_error(ctx, JS_RANGE_ERROR, "the page is out of memory");
    return JS_UNDEFINED;
}

NATIVE(title) { UNUSED; (void)argv; return js_string(ctx, web_doc_title(S->doc), (size_t)-1); }

/* [URL, character set, quirks mode (0 no, 1 limited, 2 quirks), base URL] */
NATIVE(info) {
    UNUSED;
    (void)argv;
    JSValue a = js_new_array(ctx, 0);
    if (a == JS_EXCEPTION) return a;
    if (js_set_index(ctx, a, 0, js_string(ctx, web_doc_url(S->doc), (size_t)-1)) < 0 ||
        js_set_index(ctx, a, 1, js_string(ctx, web_doc_charset(S->doc), (size_t)-1)) < 0 ||
        js_set_index(ctx, a, 2, js_int(web_doc_quirks(S->doc))) < 0 ||
        js_set_index(ctx, a, 3, js_string(ctx, web_doc_base_url(S->doc), (size_t)-1)) < 0) return JS_EXCEPTION;
    return a;
}

NATIVE(resolve) {
    UNUSED;
    STR(u, 0);
    char *r = web_doc_resolve_url(S->doc, u);
    js_free_utf8(ctx, u);
    return r ? take_str(S, ctx, r, strlen(r)) : JS_NULL;
}

/* new URL(rel, base): the absolute URL, or null when it does not parse (base undefined: rel must be absolute) */
NATIVE(resolveWith) {
    UNUSED;
    STR(rel, 0);
    char *base = js_is_undefined(argv[1]) || js_is_null(argv[1]) ? NULL : js_to_utf8(ctx, argv[1], NULL);
    if (!base && !js_is_undefined(argv[1]) && !js_is_null(argv[1])) { js_free_utf8(ctx, rel); return JS_EXCEPTION; }
    char *r = web_url_resolve(S->doc, base, rel);
    js_free_utf8(ctx, rel);
    if (base) js_free_utf8(ctx, base);
    return r ? take_str(S, ctx, r, strlen(r)) : JS_NULL;
}

NATIVE(currentScript) { UNUSED; (void)argv; return brs_wrap(S, S->current_script); }

/* a script element a script made and inserted: its text runs now (an error is reported, not thrown to the inserting script) */
NATIVE(runScript) {
    UNUSED;
    NODE(n, 0);
    STR(t, 1);
    char name[300];
    snprintf(name, sizeof name, "%s#inserted-script", web_doc_url(S->doc));
    brs_run_text(S, n, t, t_len, name);
    js_free_utf8(ctx, t);
    return JS_UNDEFINED;
}

/* ... or its src is fetched, and it runs when it arrives (brs_fetch_done); false when the loader refused the address */
NATIVE(fetchScript) {
    UNUSED;
    NODE(n, 0);
    STR(u, 1);
    int ok = brs_add_fetch(S, n, u);
    js_free_utf8(ctx, u);
    return js_bool(ok);
}

/* ... and a module script a script inserted: N.moduleScript(el, url or null, text or null); it runs as an async one (modules.c) */
NATIVE(moduleScript) {
    UNUSED;
    NODE(n, 0);
    if (!js_is_null(argv[1])) {
        STR(u, 1);
        bool ok = brs_module_inserted(S, n, u, NULL, 0);
        js_free_utf8(ctx, u);
        return js_bool(ok);
    }
    STR(t, 2);
    bool ok = brs_module_inserted(S, n, NULL, t, t_len);
    js_free_utf8(ctx, t);
    return js_bool(ok);
}

/* ---------------------------------------------------------------- the window */

NATIVE(log) {
    UNUSED;
    double level;
    if (num_arg(ctx, argv[0], &level) < 0) return JS_EXCEPTION;
    if (!(level >= 0 && level <= 2)) level = 0;                           /* (0 log, 1 warning, 2 error: nothing else is cast) */
    if (js_is_string(argv[1]) && js_string_length(argv[1]) > BR_LOG_LINE_MAX) {   /* the log keeps a line's start: copy no more of it (review F12) */
        uint16_t *u = malloc((BR_LOG_LINE_MAX + 1) * sizeof *u);
        if (!u) return js_throw_error(ctx, JS_RANGE_ERROR, "out of memory");
        size_t n = js_string_copy_utf16(argv[1], u, BR_LOG_LINE_MAX + 1);
        JSValue cut = js_string_utf16(ctx, u, n < BR_LOG_LINE_MAX + 1 ? n : BR_LOG_LINE_MAX + 1);
        free(u);
        if (cut == JS_EXCEPTION) return JS_EXCEPTION;
        size_t len = 0;
        char *t = js_to_utf8(ctx, cut, &len);
        if (!t) return JS_EXCEPTION;
        brs_log(S, (int)level, t);
        js_free_utf8(ctx, t);
        return JS_UNDEFINED;
    }
    STR(t, 1);
    brs_log(S, (int)level, t);
    js_free_utf8(ctx, t);
    return JS_UNDEFINED;
}

NATIVE(reportError) { UNUSED; brs_report(S, argv[0]); return JS_UNDEFINED; }

/* alert(): a dialog the person closes (main.c); the time it is open does not count against the script's budget. After the
 * person chose to stop the page's dialogs, alerts only go to the log. */
NATIVE(alert) {
    UNUSED;
    STR(t, 0);
    char line[400];
    snprintf(line, sizeof line, "alert: %s", t);
    brs_log(S, 0, line);
    if (!S->dialogs_blocked && S->c->host.alert) {
        uint64_t t0 = brs_mono_ms();
        if (S->c->host.alert(S->c->host.user, t)) S->dialogs_blocked = true;
        if (S->deadline) S->deadline += brs_mono_ms() - t0;
    }
    js_free_utf8(ctx, t);
    return JS_UNDEFINED;
}

NATIVE(confirm) {
    UNUSED;
    STR(t, 0);
    int r = 0;
    if (!S->dialogs_blocked && S->c->host.confirm) {
        uint64_t t0 = brs_mono_ms();
        r = S->c->host.confirm(S->c->host.user, t);
        if (S->deadline) S->deadline += brs_mono_ms() - t0;
        if (r == 2) { S->dialogs_blocked = true; r = 0; }
    }
    char line[400];
    snprintf(line, sizeof line, "confirm: %s -> %s", t, r == 1 ? "OK" : "Cancel");
    brs_log(S, 0, line);
    js_free_utf8(ctx, t);
    return js_bool(r == 1);
}

/* ---------------------------------------------------------------- requests, text, cookies, storage */

/* N.netStart(method, url, headerLines, body, mode, credentials): the request's key; a TypeError when it is refused at once.
 * mode 0 cors, 1 same-origin, 2 no-cors; credentials 0 omit, 1 same-origin, 2 include; body a string (sent as UTF-8), an
 * ArrayBuffer, or null. */
NATIVE(netStart) {
    UNUSED;
    STR(method, 0);
    char *url = js_to_utf8(ctx, argv[1], NULL);
    char *heads = js_is_null(argv[2]) || js_is_undefined(argv[2]) ? NULL : js_to_utf8(ctx, argv[2], NULL);
    double mode = 0, cred = 1;
    JSValue r = JS_EXCEPTION;
    if (!url || (!heads && !js_is_null(argv[2]) && !js_is_undefined(argv[2])) || num_arg(ctx, argv[4], &mode) < 0 || num_arg(ctx, argv[5], &cred) < 0) goto out;
    if (!(mode == 0 || mode == 1 || mode == 2) || !(cred == 0 || cred == 1 || cred == 2)) {   /* review F6: never (int) of NaN or of anything else */
        r = js_throw_error(ctx, JS_TYPE_ERROR, "the request's mode or credentials are not one the Fetch standard has");
        goto out;
    }
    {
        char *text = NULL;
        const void *body = NULL;
        size_t blen = 0;
        if (js_is_string(argv[3])) { text = js_to_utf8(ctx, argv[3], &blen); if (!text) goto out; body = text; }
        else if (!js_is_null(argv[3]) && !js_is_undefined(argv[3])) {
            body = js_array_buffer_data(ctx, argv[3], &blen);
            if (!body) { r = js_throw_error(ctx, JS_TYPE_ERROR, "the body is neither a string nor an ArrayBuffer"); goto out; }
        }
        char err[700];
        uint32_t key = brs_net_start(S, method, url, heads, body, blen, (int)mode, (int)cred, err, sizeof err);
        if (text) js_free_utf8(ctx, text);
        r = key ? js_number((double)key) : js_throw_error(ctx, JS_TYPE_ERROR, "%s", err);
    }
out:
    js_free_utf8(ctx, method);
    if (url) js_free_utf8(ctx, url);
    if (heads) js_free_utf8(ctx, heads);
    return r;
}

NATIVE(netCancel) {
    UNUSED;
    double key;
    if (num_arg(ctx, argv[0], &key) < 0) return JS_EXCEPTION;
    if (key >= 1 && key <= 4294967295.0) brs_net_cancel(S, (uint32_t)key);
    return JS_UNDEFINED;
}

/* N.wsOpen(url, protocols): a WebSocket's id; a DOMException's name heads the error when it is refused at once (websocket.c) */
NATIVE(wsOpen) {
    UNUSED;
    STR(url, 0);
    char *prot = js_is_null(argv[1]) || js_is_undefined(argv[1]) ? NULL : js_to_utf8(ctx, argv[1], NULL);
    JSValue r = JS_EXCEPTION;
    if (prot || js_is_null(argv[1]) || js_is_undefined(argv[1])) {
        char err[500];
        uint32_t id = brs_ws_open(S, url, prot ? prot : "", err, sizeof err);
        r = id ? js_number((double)id) : js_throw_error(ctx, JS_TYPE_ERROR, "%s", err);
    }
    js_free_utf8(ctx, url);
    if (prot) js_free_utf8(ctx, prot);
    return r;
}

/* N.wsSend(id, data, isText, offset, length): data a string (sent as UTF-8) or an ArrayBuffer (length bytes from offset); returns 0
 * (queued), 1 (not sent: closing) or -1 (the page's buffer was full: the WebSocket closes) */
NATIVE(wsSend) {
    UNUSED;
    double id = 0, off = 0, len = 0;
    if (num_arg(ctx, argv[0], &id) < 0) return JS_EXCEPTION;
    if (!(id >= 1 && id <= 4294967295.0)) return js_int(1);
    if (js_is_string(argv[1])) {
        size_t n = 0;
        char *t = js_to_utf8(ctx, argv[1], &n);
        if (!t) return JS_EXCEPTION;
        int rc = brs_ws_send(S, (uint32_t)id, true, t, n);
        js_free_utf8(ctx, t);
        return js_int(rc);
    }
    size_t blen = 0;
    const uint8_t *b = js_array_buffer_data(ctx, argv[1], &blen);
    if (!b) return js_throw_error(ctx, JS_TYPE_ERROR, "the data is neither a string nor an ArrayBuffer");
    if (num_arg(ctx, argv[3], &off) < 0 || num_arg(ctx, argv[4], &len) < 0) return JS_EXCEPTION;
    if (!(off >= 0 && len >= 0 && off <= (double)blen && len <= (double)blen - off)) return js_throw_error(ctx, JS_RANGE_ERROR, "the bytes to send are outside the buffer");
    return js_int(brs_ws_send(S, (uint32_t)id, false, b + (size_t)off, (size_t)len));
}

/* N.wsClose(id, code, reason): code 0 none, -1 fail a connecting one; a DOMException's name heads the error when refused */
NATIVE(wsClose) {
    UNUSED;
    double id = 0, code = 0;
    if (num_arg(ctx, argv[0], &id) < 0 || num_arg(ctx, argv[1], &code) < 0) return JS_EXCEPTION;
    if (!(id >= 1 && id <= 4294967295.0) || !(code >= -1 && code <= 65535) || code != (double)(int)code)   /* (never (int) of NaN: review F6) */
        return js_throw_error(ctx, JS_TYPE_ERROR, "InvalidAccessError: not a WebSocket or not a close code");
    STR(reason, 2);
    char err[300];
    bool ok = brs_ws_close(S, (uint32_t)id, (int)code, reason, err, sizeof err);
    js_free_utf8(ctx, reason);
    return ok ? JS_UNDEFINED : js_throw_error(ctx, JS_TYPE_ERROR, "%s", err);
}

NATIVE(wsBuffered) {
    UNUSED;
    double id = 0;
    if (num_arg(ctx, argv[0], &id) < 0) return JS_EXCEPTION;
    return js_number(id >= 1 && id <= 4294967295.0 ? brs_ws_buffered(S, (uint32_t)id) : 0);
}

/* UTF-8 bytes (an ArrayBuffer) as a string, bad bytes as U+FFFD (TextDecoder, Response.text) */
NATIVE(utf8Decode) {
    UNUSED;
    size_t n = 0;
    uint8_t *d = js_array_buffer_data(ctx, argv[0], &n);
    if (!d) return js_string(ctx, "", 0);
    size_t skip = n >= 3 && d[0] == 0xEF && d[1] == 0xBB && d[2] == 0xBF ? 3 : 0;   /* a byte order mark is not text */
    return js_string(ctx, (const char *)d + skip, n - skip);
}

NATIVE(utf8Encode) {
    UNUSED;
    size_t n = 0;
    char *t = js_to_utf8(ctx, argv[0], &n);
    if (!t) return JS_EXCEPTION;
    JSValue b = js_new_array_buffer(ctx, t, n);
    js_free_utf8(ctx, t);
    return b;
}

/* document.cookie: the cookies a script may see for the page's URL, and setting one (file:, data: and about: pages have none) */
NATIVE(cookieGet) {
    UNUSED;
    (void)argv;
    char *c = brl_cookie_get(S->c->loader, web_doc_url(S->doc));
    JSValue v = js_string(ctx, c ? c : "", (size_t)-1);
    free(c);
    return v;
}

NATIVE(cookieSet) {
    UNUSED;
    STR(t, 0);
    brl_cookie_set(S->c->loader, web_doc_url(S->doc), t);
    js_free_utf8(ctx, t);
    return JS_UNDEFINED;
}

/* UTF-8 to UTF-16 (the storage keeps code units, as JavaScript strings are) */
static uint16_t *to_u16(const char *s, size_t n, size_t *out) {
    uint16_t *b = malloc((n + 1) * 2);
    size_t o = 0;
    for (size_t i = 0; b && i < n;) {
        uint32_t c = (unsigned char)s[i++];
        int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        if (extra) c &= extra == 3 ? 0x07 : extra == 2 ? 0x0F : 0x1F;
        for (int k = 0; k < extra && i < n; k++) c = c << 6 | ((unsigned char)s[i++] & 0x3F);
        if (c >= 0x10000) { c -= 0x10000; b[o++] = (uint16_t)(0xD800 | (c >> 10)); b[o++] = (uint16_t)(0xDC00 | (c & 0x3FF)); }
        else b[o++] = (uint16_t)c;
    }
    *out = o;
    return b;
}

static uint16_t *arg_u16(JSContext *ctx, JSValue v, size_t *len) {
    size_t n = 0;
    char *t = js_to_utf8(ctx, v, &n);
    if (!t) return NULL;
    uint16_t *u = to_u16(t, n, len);
    js_free_utf8(ctx, t);
    return u;
}

/* the storage key of the page: its origin; every file: page shares "file://"; data: and about: pages have none */
static bool storage_origin(BrScript *s, char *out, size_t cap) {
    if (strcmp(s->origin, "null")) { snprintf(out, cap, "%s", s->origin); return true; }
    if (!strncasecmp(web_doc_url(s->doc), "file:", 5)) { snprintf(out, cap, "file://"); return true; }
    return false;
}

/* N.storage(area, op, key, value): area 0 localStorage, 1 sessionStorage; op 0 length, 1 key(index), 2 getItem, 3 setItem,
 * 4 removeItem, 5 clear, 6 every key */
NATIVE(storage) {
    UNUSED;
    double area, op;
    if (num_arg(ctx, argv[0], &area) < 0 || num_arg(ctx, argv[1], &op) < 0) return JS_EXCEPTION;
    char origin[300];
    if (!storage_origin(S, origin, sizeof origin))
        return js_throw_error(ctx, JS_ERROR, "SecurityError: this page has an opaque origin (%s) and no storage", web_doc_url(S->doc));
    BrStore *st = brst_get(S->c, origin, area == 0);
    if (!st) return js_throw_error(ctx, JS_RANGE_ERROR, "out of memory");
    const uint16_t *k, *v;
    size_t kl, vl;
    switch (op >= 0 && op <= 6 ? (int)op : -1) {
    case 0: return js_number((double)brst_length(st));
    case 1: {
        double i;
        if (num_arg(ctx, argv[2], &i) < 0) return JS_EXCEPTION;
        return i >= 0 && i < 4294967296.0 && brst_key(st, (size_t)i, &k, &kl) ? js_string_utf16(ctx, k, kl) : JS_NULL;
    }
    case 2: case 4: {
        uint16_t *key = arg_u16(ctx, argv[2], &kl);
        if (!key) return JS_EXCEPTION;
        JSValue r = JS_UNDEFINED;
        if (op == 2) r = brst_item(st, key, kl, &v, &vl) ? js_string_utf16(ctx, v, vl) : JS_NULL;
        else brst_remove(S->c, st, key, kl);
        free(key);
        return r;
    }
    case 3: {
        uint16_t *key = arg_u16(ctx, argv[2], &kl);
        if (!key) return JS_EXCEPTION;
        uint16_t *val = arg_u16(ctx, argv[3], &vl);
        if (!val) { free(key); return JS_EXCEPTION; }
        int rc = brst_set(S->c, st, key, kl, val, vl);
        free(key);
        free(val);
        if (rc == -1) return js_throw_error(ctx, JS_ERROR, "QuotaExceededError: the storage of %s would be larger than its %zu bytes, or all the stores together than %zu",
                                            origin, brst_quota(), brst_quota() * BR_STORAGE_ORIGINS);
        if (rc < 0) return js_throw_error(ctx, JS_RANGE_ERROR, "out of memory");
        return JS_UNDEFINED;
    }
    case 5: brst_clear(S->c, st); return JS_UNDEFINED;
    case 6: {
        JSValue a = js_new_array(ctx, 0);
        for (size_t i = 0; a != JS_EXCEPTION && brst_key(st, i, &k, &kl); i++) {
            JSValue s = js_string_utf16(ctx, k, kl);
            if (s == JS_EXCEPTION || js_set_index(ctx, a, (uint32_t)i, s) < 0) a = JS_EXCEPTION;
        }
        return a;
    }
    default: return JS_UNDEFINED;
    }
}

/* ---------------------------------------------------------------- input.files */

/* N.chosenVersion(input): a number that changes whenever the person chooses a file for the input (0: none chosen) */
NATIVE(chosenVersion) {
    UNUSED;
    NODE(n, 0);
    const struct BrChosen *ch = core_chosen(S->p, n);
    return js_number(ch ? (double)ch->version : 0);
}

/* N.chosenFile(input): [name, ArrayBuffer, type, lastModified ms] of the chosen file, read now; null when it cannot be */
NATIVE(chosenFile) {
    UNUSED;
    NODE(n, 0);
    const struct BrChosen *ch = core_chosen(S->p, n);
    if (!ch) return JS_NULL;
    size_t len = 0;
    char why[300];
    uint8_t *bytes = core_read_upload(ch->path, &len, why, sizeof why);
    if (!bytes) { brs_log(S, 2, why); return JS_NULL; }
    struct stat st;
    double modified = stat(ch->path, &st) == 0 ? (double)st.st_mtime * 1000.0 : 0;
    const char *base = strrchr(ch->path, '/');
    JSValue a = js_new_array(ctx, 0);
    if (a != JS_EXCEPTION &&
        (js_set_index(ctx, a, 0, js_string(ctx, base ? base + 1 : ch->path, (size_t)-1)) < 0 || js_set_index(ctx, a, 1, js_new_array_buffer(ctx, bytes, len)) < 0 ||
         js_set_index(ctx, a, 2, js_string(ctx, core_mime_of(ch->path), (size_t)-1)) < 0 || js_set_index(ctx, a, 3, js_number(modified)) < 0)) a = JS_EXCEPTION;
    free(bytes);
    return a;
}

/* ---------------------------------------------------------------- navigation and history (HTML 7.2.4, 7.4.3) */

/* N.navigate(url, how): how 0 location.assign (a new entry), 1 replace, 2 reload; resolved against the document. The navigation
 * happens after the running script returns (brc_navigate defers it); a page no longer on screen navigates nothing. */
NATIVE(navigate) {
    UNUSED;
    double how;
    if (num_arg(ctx, argv[1], &how) < 0) return JS_EXCEPTION;
    if (S->p != S->c->page) return JS_UNDEFINED;
    if (how == 2) { brc_navigate(S->c, S->p->url, BR_NAV_RELOAD); return JS_UNDEFINED; }
    STR(u, 0);
    char *abs = web_doc_resolve_url(S->doc, u);
    if (!abs) {
        JSValue e = js_throw_error(ctx, JS_ERROR, "SyntaxError: \"%.200s\" is not a URL", u);
        js_free_utf8(ctx, u);
        return e;
    }
    js_free_utf8(ctx, u);
    brc_navigate(S->c, abs, how == 1 ? BR_NAV_REPLACE : BR_NAV_LINK);
    web_free(S->doc, abs);
    return JS_UNDEFINED;
}

/* HTML (the History interface), "can have its URL rewritten": http(s) within the same origin, file: with the same path, anything
 * else only in its fragment */
static bool url_rewritable(const char *doc_url, const char *target) {
    char a[300], b[300];
    bool ha = br_origin(doc_url, a, sizeof a), hb = br_origin(target, b, sizeof b);
    if (ha || hb) return ha && hb && !strcmp(a, b);
    size_t cut = !strncasecmp(doc_url, "file:", 5) && !strncasecmp(target, "file:", 5) ? strcspn(doc_url, "?#") : strcspn(doc_url, "#");
    size_t cut2 = !strncasecmp(target, "file:", 5) && !strncasecmp(doc_url, "file:", 5) ? strcspn(target, "?#") : strcspn(target, "#");
    return cut == cut2 && !strncmp(doc_url, target, cut);
}

/* N.pushState(json or null, url or null, replace): history.pushState and replaceState; at most 200 calls in 10 s (a page that
 * calls it in a loop would fill the document's memory with URLs) */
NATIVE(pushState) {
    UNUSED;
    BrPage *p = S->p;
    if (p != S->c->page) return js_throw_error(ctx, JS_ERROR, "SecurityError: this document is not the one on screen");
    uint64_t now = brs_mono_ms();
    if (now - p->hist_window_ms > 10000) { p->hist_window_ms = now; p->hist_calls = 0; }
    if (++p->hist_calls > 200) return js_throw_error(ctx, JS_ERROR, "SecurityError: more than 200 calls of history.pushState and replaceState in 10 seconds");
    char *abs = NULL;
    if (!js_is_null(argv[1]) && !js_is_undefined(argv[1])) {
        STR(u, 1);
        abs = web_doc_resolve_url(S->doc, u);
        if (!abs) {
            JSValue e = js_throw_error(ctx, JS_ERROR, "SyntaxError: \"%.200s\" is not a URL", u);
            js_free_utf8(ctx, u);
            return e;
        }
        js_free_utf8(ctx, u);
        if (strlen(abs) >= BR_MAX_URL || !url_rewritable(web_doc_url(S->doc), abs)) {
            JSValue e = js_throw_error(ctx, JS_ERROR, "SecurityError: the document at %.200s cannot take the URL %.200s", web_doc_url(S->doc), abs);
            web_free(S->doc, abs);
            return e;
        }
    }
    char *json = NULL;
    if (!js_is_null(argv[0])) {
        json = js_to_utf8(ctx, argv[0], NULL);
        if (!json) { if (abs) web_free(S->doc, abs); return JS_EXCEPTION; }
    }
    char url[BR_MAX_URL];
    snprintf(url, sizeof url, "%s", abs ? abs : p->url);
    if (abs) web_free(S->doc, abs);
    brc_push_state(S->c, p, url, json, js_to_bool(ctx, argv[2]));
    if (json) js_free_utf8(ctx, json);
    return JS_UNDEFINED;
}

/* N.historyInfo(): [history.length, the state of the document's entry as JSON or null, a number that changes with the state] */
NATIVE(historyInfo) {
    UNUSED;
    (void)argv;
    JSValue a = js_new_array(ctx, 0);
    if (a == JS_EXCEPTION) return a;
    if (js_set_index(ctx, a, 0, js_int(brc_history_length(S->c))) < 0 || js_set_index(ctx, a, 1, str_or_null(ctx, S->p->hstate)) < 0 ||
        js_set_index(ctx, a, 2, js_number((double)S->p->hversion)) < 0) return JS_EXCEPTION;
    return a;
}

NATIVE(historyGo) {
    UNUSED;
    double d;
    if (num_arg(ctx, argv[0], &d) < 0) return JS_EXCEPTION;
    if (S->p == S->c->page && d == d && d > -1000 && d < 1000) brc_history_go(S->c, (int)d);
    return JS_UNDEFINED;
}

NATIVE(observing) {
    UNUSED;
    double n;
    if (num_arg(ctx, argv[0], &n) < 0) return JS_EXCEPTION;
    S->observers = n > 0 ? 1 : 0;
    return JS_UNDEFINED;
}

NATIVE(setTimer) {
    UNUSED;
    double delay;
    if (num_arg(ctx, argv[0], &delay) < 0) return JS_EXCEPTION;
    return js_int(brs_timer_add(S, delay, js_to_bool(ctx, argv[1])));
}

NATIVE(clearTimer) {
    UNUSED;
    double id;
    if (num_arg(ctx, argv[0], &id) < 0) return JS_EXCEPTION;
    if (id >= 1 && id <= 4294967295.0) brs_timer_clear(S, (uint32_t)id);
    return JS_UNDEFINED;
}

NATIVE(now) {
    UNUSED;
    (void)argv;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    double ms = (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
    return js_number(ms - (double)S->t0);
}

/* ---------------------------------------------------------------- the table */

JSValue brs_natives(BrScript *s) {
    static const struct { const char *name; JSNativeFunction *fn; int length; } list[] = {
#define F(n, len) { #n, n_##n, len }
        F(setProtos, 1), F(document, 0), F(body, 0), F(head, 0), F(type, 1), F(ns, 1), F(name, 1), F(parent, 1), F(first, 1), F(last, 1), F(next, 1), F(prev, 1), F(content, 1),
        F(kids, 1), F(ekids, 1), F(connected, 1), F(text, 1), F(setText, 2), F(data, 1), F(setData, 2), F(attr, 2), F(setAttr, 3),
        F(rmAttr, 2), F(attrs, 1), F(create, 1), F(createNS, 2), F(createText, 1), F(createComment, 1), F(createFragment, 0),
        F(insert, 3), F(remove, 2), F(clone, 2), F(html, 2), F(setHtml, 2), F(byId, 1), F(query, 2), F(queryAll, 2), F(byTag, 2),
        F(byClass, 2), F(matches, 3), F(contains, 2), F(compare, 2), F(styleGet, 2), F(styleSet, 4), F(computed, 2), F(rect, 1),
        F(view, 0), F(scrollTo, 2), F(elScroll, 1), F(setElScroll, 3), F(hit, 2), F(value, 1), F(setValue, 2), F(checked, 1),
        F(setChecked, 2), F(selIndex, 1), F(setSelIndex, 2), F(focus, 1), F(blur, 1), F(active, 0), F(activate, 1), F(submit, 1),
        F(write, 1), F(title, 0), F(info, 0), F(resolve, 1), F(resolveWith, 2), F(currentScript, 0), F(runScript, 2), F(fetchScript, 2), F(log, 2), F(reportError, 1), F(alert, 1), F(confirm, 1), F(observing, 1),
        F(netStart, 6), F(netCancel, 1), F(utf8Decode, 1), F(utf8Encode, 1), F(cookieGet, 0), F(cookieSet, 1), F(storage, 4),
        F(navigate, 2), F(pushState, 3), F(historyInfo, 0), F(historyGo, 1), F(moduleScript, 3), F(chosenVersion, 1), F(chosenFile, 1),
        F(setTimer, 2), F(clearTimer, 1), F(now, 0), F(wsOpen, 2), F(wsSend, 5), F(wsClose, 3), F(wsBuffered, 1),
#undef F
    };
    JSValue o = js_new_object(s->ctx);
    if (o == JS_EXCEPTION) return o;
    for (size_t i = 0; i < sizeof list / sizeof list[0]; i++) {
        JSValue f = js_new_function(s->ctx, list[i].fn, list[i].name, list[i].length, s);
        if (f == JS_EXCEPTION || js_define_str(s->ctx, o, list[i].name, f, JS_PROP_HIDDEN) < 0) return JS_EXCEPTION;
    }
    return o;
}
