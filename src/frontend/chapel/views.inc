/* Internal Chapel ref formals carry their element stride. Owning arrays
 * retain direct indexing so existing contiguous loops stay vectorizable. */
static void stride(Parser *p, Symbol *a, int axis) {
    if (a->strided) emit(p, "stride%d_%d", a->id, axis);
    else if (!axis && a->domain->rank == 2) emit(p, "n%d_1", a->domain->id);
    else emit(p, "1");
}

static void view_decl(Parser *p, Symbol *a) {
    Symbol *base = a->slice;
    int id = a->id, parent = base->domain->id, j = 0;
    emit(p, "long long off%d = 0;\n", id);
    for (int i = 0; i < base->domain->rank; i++) {
        if (a->fixed[i]) {
            emit(p, "off%d += ", id);
            offset(p, base->domain, i, a->fixed[i]);
            emit(p, " * ");
            stride(p, base, i);
            emit(p, ";\n");
            continue;
        }
        Domain *d = a->domain;
        emit(p, "long long stride%d_%d = ", id, j);
        stride(p, base, i);
        emit(p, ";\nlong long lo%d_%d = ", id, j);
        if (!d->lo[j]) {
            emit(p, "lo%d_%d; int n%d_%d = n%d_%d;\n", parent, i, id, j, parent, i);
        } else {
            expr(p, d->lo[j]);
            emit(p, "; int n%d_%d = ch_extent(lo%d_%d, ", id, j, id, j);
            expr(p, d->hi[j]);
            emit(p, ", %d);\n", d->inclusive[j]);
            emit(p, "off%d += ch_slice(lo%d_%d, n%d_%d, lo%d_%d, n%d_%d) * stride%d_%d;\n",
                 id, id, j, id, j, parent, i, parent, i, id, j);
        }
        j++;
    }
    emit(p, "long long size%d = (long long)n%d_0", id, id);
    if (j == 2) emit(p, " * n%d_1", id);
    emit(p, ";\n%s *v%d = v%d; if (size%d) v%d += off%d;\n",
         ctype(p, a->type), id, base->id, id, id, id);
}

static void flat_element(Parser *p, Symbol *s, int r) {
    int id = s->id;
    emit(p, "v%d[", id);
    if (!s->strided) emit(p, "r%d", r);
    else if (s->domain->rank == 1) emit(p, "r%d * stride%d_0", r, id);
    else emit(p, "(r%d / n%d_1) * stride%d_0 + (r%d %% n%d_1) * stride%d_1", r, id, id, r, id, id);
    emit(p, "]");
}

/* Only a potentially overlapping assignment needs a value snapshot.
 * Reading a slice, reducing it or passing it by reference never allocates. */
static bool may_overlap(Symbol *out, Expr *e) {
    if (!e) return false;
    if (e->kind == VARIABLE && e->symbol->domain && e->symbol != out) {
        Symbol *in = e->symbol;
        while (in->slice) in = in->slice;
        while (out->slice) out = out->slice;
        return in == out || (in->borrowed && out->borrowed && (in->strided || out->strided));
    }
    return may_overlap(out, e->left) || may_overlap(out, e->right);
}
