/* A settled promise owns the value or rejection reason. No pending state
 * or event queue is needed for this subset. */
static CfTsAny *cf_ts_settled(CfTsAny *owned, bool rejected) {
    TsPromise *p = malloc(sizeof(TsPromise));
    if (!p) abort();
    p->value.tag = CF_TS_PROMISE;
    p->value.lifetime.refs = 1;
    p->result = owned;
    p->rejected = rejected;
    p->pump = 0;
    return &p->value;
}

CfTsAny *__cf_ts_promise(CfTsAny *value, bool rejected) {
    if (!rejected && value->tag == CF_TS_PROMISE) return __cf_ts_any_retain(value);
    return cf_ts_settled(__cf_ts_any_retain(value), rejected);
}

/* Consume the async call's return value or pending exception. Async calls
 * always return a fresh promise, even when adopting another promise. */
CfTsAny *__cf_ts_finish_async(CfTsAny *value) {
    if (__cf_ts_pending(true)) return cf_ts_settled(__cf_ts_catch(), true);
    if (value->tag != CF_TS_PROMISE) return cf_ts_settled(value, false);
    TsPromise *p = (TsPromise *)value;
    if (p->pump) p->pump();
    CfTsAny *result = cf_ts_settled(__cf_ts_any_retain(p->result), p->rejected);
    __cf_ts_any_release(value);
    return result;
}

CfTsAny *__cf_ts_await(CfTsAny *value) {
    if (value->tag != CF_TS_PROMISE) return __cf_ts_any_retain(value);
    TsPromise *p = (TsPromise *)value;
    if (p->pump) p->pump();
    if (!p->rejected) return __cf_ts_any_retain(p->result);
    __cf_ts_raise(__cf_ts_any_retain(p->result), false);
    return 0;
}
