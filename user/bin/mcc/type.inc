/* type.inc -- C types, and the pass that gives every expression node its type (usual arithmetic conversions etc.). */

static Type t_void = {TY_VOID, 1, 1};
static Type t_bool = {TY_BOOL, 1, 1};
static Type t_char = {TY_CHAR, 1, 1};
static Type t_short = {TY_SHORT, 2, 2};
static Type t_int = {TY_INT, 4, 4};
static Type t_long = {TY_LONG, 8, 8};
static Type t_uchar = {TY_CHAR, 1, 1, true};
static Type t_ushort = {TY_SHORT, 2, 2, true};
static Type t_uint = {TY_INT, 4, 4, true};
static Type t_ulong = {TY_LONG, 8, 8, true};
static Type t_float = {TY_FLOAT, 4, 4};
static Type t_double = {TY_DOUBLE, 8, 8};

Type *ty_void = &t_void;
Type *ty_bool = &t_bool;
Type *ty_char = &t_char;
Type *ty_short = &t_short;
Type *ty_int = &t_int;
Type *ty_long = &t_long;
Type *ty_uchar = &t_uchar;
Type *ty_ushort = &t_ushort;
Type *ty_uint = &t_uint;
Type *ty_ulong = &t_ulong;
Type *ty_float = &t_float;
Type *ty_double = &t_double;

static Type *new_type(TypeKind kind, int size, int align) {
    Type *ty = xcalloc(sizeof(Type));
    ty->kind = kind;
    ty->size = size;
    ty->align = align;
    return ty;
}

bool is_integer(Type *ty) {
    TypeKind k = ty->kind;
    return k == TY_BOOL || k == TY_CHAR || k == TY_SHORT || k == TY_INT || k == TY_LONG || k == TY_ENUM;
}

bool is_flonum(Type *ty) {
    return ty->kind == TY_FLOAT || ty->kind == TY_DOUBLE;
}

bool is_numeric(Type *ty) {
    return is_integer(ty) || is_flonum(ty);
}

bool is_compatible(Type *t1, Type *t2) {
    if (t1 == t2) return true;
    if (t1->origin) return is_compatible(t1->origin, t2);
    if (t2->origin) return is_compatible(t1, t2->origin);
    if (t1->kind != t2->kind) return false;
    switch (t1->kind) {
    case TY_CHAR:
    case TY_SHORT:
    case TY_INT:
    case TY_LONG:
        return t1->is_unsigned == t2->is_unsigned;
    case TY_FLOAT:
    case TY_DOUBLE:
    case TY_VOID:
    case TY_BOOL:
    case TY_ENUM:
        return true;
    case TY_PTR:
        return is_compatible(t1->base, t2->base);
    case TY_FUNC: {
        if (!is_compatible(t1->return_ty, t2->return_ty)) return false;
        if (t1->is_variadic != t2->is_variadic) return false;
        Type *p1 = t1->params;
        Type *p2 = t2->params;
        for (; p1 && p2; p1 = p1->next, p2 = p2->next)
            if (!is_compatible(p1, p2)) return false;
        return p1 == NULL && p2 == NULL;
    }
    case TY_ARRAY:
        if (!is_compatible(t1->base, t2->base)) return false;
        return t1->array_len < 0 || t2->array_len < 0 || t1->array_len == t2->array_len;
    default:
        return false;
    }
}

Type *copy_type(Type *ty) {
    Type *ret = xcalloc(sizeof(Type));
    *ret = *ty;
    ret->origin = ty;
    ret->clones = NULL;
    ret->clone_next = NULL;
    if (ty->size < 0 && (ty->kind == TY_STRUCT || ty->kind == TY_UNION)) {
        /* `const struct S *` before S is defined: the copy has to learn about the definition when it comes */
        ret->clone_next = ty->clones;
        ty->clones = ret;
    }
    return ret;
}

/* S has just been defined (done is the completed type): its qualified copies get the members and the size, and keep their qualifiers */
static void complete_clones(Type *done, Type *clones) {
    for (Type *c = clones; c; c = c->clone_next) {
        Type *sub = c->clones, *next = c->clone_next, *org = c->origin, *link = c->next;
        bool k = c->is_const, v = c->is_volatile;
        Token *nm = c->name, *np = c->name_pos;
        *c = *done;
        c->is_const = k;
        c->is_volatile = v;
        c->name = nm;
        c->name_pos = np;
        c->origin = org;
        c->next = link;
        c->clone_next = next;
        c->clones = NULL;
        complete_clones(done, sub);
    }
}

Type *pointer_to(Type *base) {
    Type *ty = new_type(TY_PTR, 8, 8);
    ty->base = base;
    ty->is_unsigned = true;
    return ty;
}

Type *func_type(Type *return_ty) {
    /* sizeof(function) is 1 like in GNU C, so pointer arithmetic on function pointers works byte-wise */
    Type *ty = new_type(TY_FUNC, 1, 1);
    ty->return_ty = return_ty;
    ty->has_proto = true;
    return ty;
}

Type *array_of(Type *base, int len) {
    Type *ty = new_type(TY_ARRAY, len < 0 ? -1 : base->size * len, base->align);
    ty->base = base;
    ty->array_len = len;
    return ty;
}

Type *enum_type(void) {
    return new_type(TY_ENUM, 4, 4);
}

Type *struct_type(void) {
    return new_type(TY_STRUCT, 0, 1);
}

static i64 eval(Node *node);

/* wraps a value to the width and signedness of an integer type */
static i64 wrap_int(i64 v, Type *ty) {
    if (ty->kind == TY_BOOL) return v != 0;
    switch (ty->size) {
    case 1:
        return ty->is_unsigned ? (i64)(u8)v : (i64)(i8)v;
    case 2:
        return ty->is_unsigned ? (i64)(u16)v : (i64)(i16)v;
    case 4:
        return ty->is_unsigned ? (i64)(u32)v : (i64)(i32)v;
    default:
        return v;
    }
}

static bool is_int_const(Node *n) {
    return n && n->kind == ND_NUM && n->ty && is_integer(n->ty);
}

static bool is_flo_const(Node *n) {
    return n && n->kind == ND_NUM && n->ty && is_flonum(n->ty);
}

/* A cast of a constant is a constant (the compiler folds what it cheaply can). */
static bool is_const_expr(Node *node);
static double eval_double(Node *node);

Node *new_cast(Node *expr, Type *ty) {
    add_type(expr);
    Node *node = xcalloc(sizeof(Node));
    node->kind = ND_CAST;
    node->tok = expr->tok;
    node->lhs = expr;
    node->ty = copy_type(ty);
    if (is_int_const(expr) && is_integer(ty)) {
        node->kind = ND_NUM;
        node->val = wrap_int(expr->val, ty);
        node->lhs = NULL;
    } else if (is_int_const(expr) && is_flonum(ty)) {
        node->kind = ND_NUM;
        double d = expr->ty->is_unsigned && expr->ty->size == 8 ? (double)(u64)expr->val : (double)expr->val;
        node->fval = ty->kind == TY_FLOAT ? (double)(float)d : d;
        node->lhs = NULL;
    } else if (is_flo_const(expr) && is_flonum(ty)) {
        node->kind = ND_NUM;
        node->fval = ty->kind == TY_FLOAT ? (double)(float)expr->fval : expr->fval;
        node->lhs = NULL;
    } else if (general_regs_only && is_integer(ty) && is_flonum(expr->ty) && is_const_expr(expr)) {
        /* -mgeneral-regs-only: (int)(1.5 * 2) is a constant, not code that would need SSE (gcc folds it too) */
        double d = eval_double(expr);
        node->kind = ND_NUM;
        node->val = wrap_int(ty->is_unsigned && ty->size == 8 && d >= 9223372036854775808.0 ? (i64)(u64)d : (i64)d, ty);
        node->lhs = NULL;
    }
    return node;
}

static Type *get_common_type(Type *ty1, Type *ty2) {
    if (ty1->base) return pointer_to(ty1->base);
    if (ty1->kind == TY_FUNC) return pointer_to(ty1);
    if (ty2->kind == TY_FUNC) return pointer_to(ty2);
    if (ty1->kind == TY_DOUBLE || ty2->kind == TY_DOUBLE) return ty_double;
    if (ty1->kind == TY_FLOAT || ty2->kind == TY_FLOAT) return ty_float;
    if (ty1->size < 4) ty1 = ty_int;
    if (ty2->size < 4) ty2 = ty_int;
    if (ty1->kind == TY_ENUM) ty1 = ty_int;
    if (ty2->kind == TY_ENUM) ty2 = ty_int;
    if (ty1->size != ty2->size) return (ty1->size < ty2->size) ? ty2 : ty1;
    if (ty2->is_unsigned) return ty2;
    return ty1;
}

/* The usual arithmetic conversions (6.3.1.8): both operands end up with the same type. */
static void usual_arith_conv(Node **lhs, Node **rhs) {
    Type *ty = get_common_type((*lhs)->ty, (*rhs)->ty);
    *lhs = new_cast(*lhs, ty);
    *rhs = new_cast(*rhs, ty);
}

/* Constant folding of integer operators whose operands are constants. */
static void fold_const(Node *node) {
    if (!node->ty || !is_integer(node->ty)) return;
    bool two = false;
    switch (node->kind) {
    case ND_ADD:
    case ND_SUB:
    case ND_MUL:
    case ND_DIV:
    case ND_MOD:
    case ND_BITAND:
    case ND_BITOR:
    case ND_BITXOR:
    case ND_SHL:
    case ND_SHR:
    case ND_EQ:
    case ND_NE:
    case ND_LT:
    case ND_LE:
    case ND_LOGAND:
    case ND_LOGOR:
        two = true;
        break;
    case ND_NEG:
    case ND_NOT:
    case ND_BITNOT:
        break;
    default:
        return;
    }
    if (!is_int_const(node->lhs)) return;
    if (two) {
        if (!is_int_const(node->rhs)) return;
        if (node->kind == ND_DIV || node->kind == ND_MOD) {
            if (node->rhs->val == 0 || node->rhs->val == -1) return;
        }
        if (node->kind == ND_SHL || node->kind == ND_SHR) {
            if (node->rhs->val < 0 || node->rhs->val >= node->lhs->ty->size * 8) return;
        }
        if (node->lhs->ty->size < 4 && node->kind != ND_LOGAND && node->kind != ND_LOGOR) return;
    }
    i64 v = eval(node);
    node->kind = ND_NUM;
    node->val = wrap_int(v, node->ty);
    node->lhs = node->rhs = NULL;
}

void add_type(Node *node) {
    if (!node || node->ty) return;

    add_type(node->lhs);
    add_type(node->rhs);
    add_type(node->cond);
    add_type(node->then);
    add_type(node->els);
    add_type(node->init);
    add_type(node->inc);

    for (Node *n = node->body; n; n = n->next) add_type(n);
    for (Node *n = node->args; n; n = n->next) add_type(n);

    switch (node->kind) {
    case ND_NUM:
        node->ty = ty_int;
        return;
    case ND_ADD:
    case ND_SUB:
    case ND_MUL:
    case ND_DIV:
    case ND_MOD:
    case ND_BITAND:
    case ND_BITOR:
    case ND_BITXOR:
        usual_arith_conv(&node->lhs, &node->rhs);
        node->ty = node->lhs->ty;
        fold_const(node);
        return;
    case ND_NEG: {
        Type *ty = get_common_type(ty_int, node->lhs->ty);
        node->lhs = new_cast(node->lhs, ty);
        node->ty = ty;
        if (is_flo_const(node->lhs)) {
            node->kind = ND_NUM;
            node->fval = -node->lhs->fval;
            node->lhs = NULL;
            return;
        }
        fold_const(node);
        return;
    }
    case ND_ASSIGN:
        if (node->lhs->ty->kind == TY_ARRAY) error_tok(node->lhs->tok, "not an lvalue");
        if (node->lhs->ty->kind != TY_STRUCT && node->lhs->ty->kind != TY_UNION) node->rhs = new_cast(node->rhs, node->lhs->ty);
        node->ty = node->lhs->ty;
        return;
    case ND_EQ:
    case ND_NE:
    case ND_LT:
    case ND_LE:
        usual_arith_conv(&node->lhs, &node->rhs);
        node->ty = ty_int;
        fold_const(node);
        return;
    case ND_FUNCALL:
        node->ty = node->func_ty->return_ty;
        return;
    case ND_NOT:
    case ND_LOGOR:
    case ND_LOGAND:
        node->ty = ty_int;
        fold_const(node);
        return;
    case ND_BITNOT:
    case ND_SHL:
    case ND_SHR: {
        /* the result has the promoted type of the left operand */
        Type *ty = node->lhs->ty;
        if (ty->size < 4 || ty->kind == TY_ENUM) {
            node->lhs = new_cast(node->lhs, ty_int);
            ty = ty_int;
        }
        node->ty = ty;
        fold_const(node);
        return;
    }
    case ND_VAR:
        node->ty = node->var->ty;
        return;
    case ND_COND:
        if (node->then->ty->kind == TY_VOID || node->els->ty->kind == TY_VOID) {
            node->ty = ty_void;
        } else if ((node->then->ty->kind == TY_STRUCT || node->then->ty->kind == TY_UNION) &&
                   node->then->ty->kind == node->els->ty->kind) {
            node->ty = node->then->ty;
        } else {
            usual_arith_conv(&node->then, &node->els);
            node->ty = node->then->ty;
        }
        return;
    case ND_COMMA:
        node->ty = node->rhs->ty;
        return;
    case ND_MEMBER:
        node->ty = node->member->ty;
        return;
    case ND_ADDR: {
        Type *ty = node->lhs->ty;
        node->ty = pointer_to(ty);
        return;
    }
    case ND_DEREF:
        if (!node->lhs->ty->base) error_tok(node->tok, "invalid pointer dereference");
        if (node->lhs->ty->base->kind == TY_VOID) error_tok(node->tok, "dereferencing a void pointer");
        node->ty = node->lhs->ty->base;
        return;
    case ND_STMT_EXPR:
        if (node->body) {
            Node *stmt = node->body;
            while (stmt->next) stmt = stmt->next;
            if (stmt->kind == ND_EXPR_STMT) {
                node->ty = stmt->lhs->ty;
                return;
            }
        }
        node->ty = ty_void;
        return;
    default:
        return;
    }
}
