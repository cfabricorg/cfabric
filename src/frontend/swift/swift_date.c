#include "swift_internal.h"

/* Foundation stores Double seconds relative to 2001-01-01 00:00:00 UTC. */
#define SW_REFERENCE_EPOCH 978307200LL

static SwVal interval_constant(int64_t seconds) {
    return (SwVal){.type = SW_TYPE_INT, .integer_literal = 1, .n = 1, .w = {sw_const(seconds)}};
}

static SwVal seconds_of(SwVal date) {
    return (SwVal){.type = SW_TYPE_DOUBLE, .n = 1, .w = {date.w[0]}};
}

SwVal sw_date_now(SwiftParser *p, int line) {
    if (g_cf.cli_flags & CLI_VERILOG) sw_die(line, "Date() requires native macOS");
    uint16_t clock_id = sw_const(0); /* Darwin CLOCK_REALTIME */
    CType type = {.base = TY_I32};
    uint16_t ns = sw_extern_call(p, "clock_gettime_nsec_np", (CType){.base = TY_U64},
                                 &clock_id, 1, &type, line);
    ns = sw_node(OP_SUB, FLAG_PURE, 0, ns, sw_const(SW_REFERENCE_EPOCH * 1000000000), WIRE_NONE, 0);
    uint16_t fp = sw_node(OP_ITOF, FLAG_PURE | FLAG_FLOAT, 0, ns, WIRE_NONE, WIRE_NONE, 0);
    SwVal delta = {.type = SW_TYPE_DOUBLE, .n = 1, .w = {sw_double_bits(p, fp, 0)}};
    SwVal date = sw_binary(p, delta, "/", interval_constant(1000000000), line);
    date.type = sw_type_intern(p, SW_T_DATE, 0, 0);
    return date;
}

SwVal sw_date_init(SwiftParser *p, int line) {
    if (sw_accept_sym(p, ".")) {
        if (p->lex.t.kind == SW_ID && (!strcmp(p->lex.t.text, "distantPast") ||
                                       !strcmp(p->lex.t.text, "distantFuture"))) {
            int past = !strcmp(p->lex.t.text, "distantPast");
            sw_next(&p->lex);
            SwVal date = sw_convert(p, interval_constant(past ? -63114076800LL : 63113904000LL),
                                    SW_TYPE_DOUBLE, line);
            date.type = sw_type_intern(p, SW_T_DATE, 0, 0);
            return date;
        }
        if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "now"))
            sw_die(line, "expected Date.now, Date.distantPast or Date.distantFuture");
        sw_next(&p->lex);
        return sw_date_now(p, line);
    }
    sw_expect_sym(p, "(");
    if (sw_accept_sym(p, ")")) return sw_date_now(p, line);
    SwToken label = p->lex.t;
    if (label.kind != SW_ID)
        sw_die(line, "expected timeIntervalSince1970 or timeIntervalSinceReferenceDate");
    sw_next(&p->lex);
    sw_expect_sym(p, ":");
    SwVal interval = sw_convert(p, sw_expr(p, 1), SW_TYPE_DOUBLE, line);
    sw_expect_sym(p, ")");
    return sw_date_from_interval(p, label.text, interval, line);
}

SwVal sw_date_from_interval(SwiftParser *p, const char *label, SwVal interval, int line) {
    if (interval.type != SW_TYPE_DOUBLE) sw_die(line, "Date requires a TimeInterval");
    int unix_epoch = !strcmp(label, "timeIntervalSince1970");
    if (!unix_epoch && strcmp(label, "timeIntervalSinceReferenceDate"))
        sw_die(line, "expected timeIntervalSince1970 or timeIntervalSinceReferenceDate");
    if (unix_epoch) interval = sw_binary(p, interval, "-", interval_constant(SW_REFERENCE_EPOCH), line);
    return (SwVal){.type = sw_type_intern(p, SW_T_DATE, 0, 0), .n = 1, .w = {interval.w[0]}};
}

SwVal sw_date_member(SwiftParser *p, SwVal date, const char *field, int line) {
    SwVal seconds = seconds_of(date);
    if (!strcmp(field, "timeIntervalSinceReferenceDate")) return seconds;
    if (!strcmp(field, "timeIntervalSince1970"))
        return sw_binary(p, seconds, "+", interval_constant(SW_REFERENCE_EPOCH), line);
    if (!strcmp(field, "timeIntervalSinceNow"))
        return sw_binary(p, seconds, "-", seconds_of(sw_date_now(p, line)), line);
    int add = !strcmp(field, "addingTimeInterval");
    if (!add && strcmp(field, "timeIntervalSince")) sw_die(line, "unsupported Date member '%s'", field);
    sw_expect_sym(p, "(");
    SwVal arg = sw_convert(p, sw_expr(p, 1), add ? SW_TYPE_DOUBLE : date.type, line);
    sw_expect_sym(p, ")");
    if (!add) return sw_binary(p, seconds, "-", seconds_of(arg), line);
    SwVal result = sw_binary(p, seconds, "+", arg, line);
    result.type = date.type;
    return result;
}
