/* UTC dates for numeric timestamps and ISO-8601 strings. Use the host
 * calendar routines for normalization, keeping milliseconds in JS units. */
typedef struct {
    int sec, min, hour, day, month, year, weekday, yearday, dst;
    long offset;
    char *zone;
} TsDateParts;

typedef struct { long seconds, micros; } TsClock;
int gettimeofday(TsClock *tv, void *zone);
long timegm(TsDateParts *parts);
TsDateParts *gmtime_r(const long *seconds, TsDateParts *parts);
char *strptime(const char *s, const char *format, TsDateParts *parts);

static double cf_ts_date_now(void) {
    TsClock tv;
    tv.micros = 0;
    if (gettimeofday(&tv, 0)) return 0.0 / 0.0;
    return (double)tv.seconds*1000 + tv.micros/1000;
}

static double cf_ts_date_parse(CfTsString *text) {
    char *start = cf_ts_encode_utf8(text, 0);
    if (!start) return 0.0 / 0.0;
    TsDateParts parts = {0};
    char *s = strptime(start, "%Y-%m-%d", &parts);
    if (s && *s == 'T') s = strptime(s+1, "%H:%M:%S", &parts);
    int ms = 0;
    if (s && *s == '.') {
        int scale = 100;
        s++;
        while (*s >= '0' && *s <= '9') {
            ms += (*s++ - '0') * scale;
            scale /= 10;
        }
    }
    if (s && *s == 'Z') s++;
    double result = s && !*s ? (double)timegm(&parts)*1000 + ms : 0.0 / 0.0;
    free(start);
    return result;
}

static CfTsAny *cf_ts_date_method(CfTsAny *name, CfTsAny *self, CfTsAny *args) {
    const CfTsString *op = name->as.string;
    if (cf_ts_node_equal(op, "now")) return __cf_ts_any_from_number(cf_ts_date_now());
    if (self->tag != CF_TS_OBJECT || ((TsAggregate *)self)->prototype != cf_ts_date_proto)
        return cf_ts_type_error("invalid Date receiver");
    CfTsAny *time = cf_ts_node_get(self, "timestamp");
    if (!time || time->tag != CF_TS_NUMBER) return cf_ts_type_error("invalid Date");
    if (cf_ts_node_equal(op, "getTime") || cf_ts_node_equal(op, "valueOf")) return __cf_ts_any_retain(time);
    double n = time->as.number;
    if (!(n >= -8640000000000000.0 && n <= 8640000000000000.0)) return cf_ts_type_error("invalid time value");
    long seconds = (long)n / 1000;
    int ms = (long)n % 1000;
    if (ms < 0) { seconds--; ms += 1000; }
    TsDateParts parts;
    if (!gmtime_r(&seconds, &parts)) return cf_ts_type_error("invalid date");
    char text[48];
    snprintf(text, sizeof(text), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
             parts.year+1900, parts.month+1, parts.day, parts.hour, parts.min, parts.sec, ms);
    return cf_ts_box_owned_string(cf_ts_node_text(text));
}

static CfTsAny *cf_ts_new_date(CfTsAny *args) {
    CfTsAny *arg = cf_ts_argument(args, 0);
    double n;
    if (!args->as.collection->length) n = cf_ts_date_now();
    else if (arg->tag == CF_TS_STRING) n = cf_ts_date_parse(arg->as.string);
    else if (arg->tag == CF_TS_OBJECT && ((TsAggregate *)arg)->prototype == cf_ts_date_proto)
        n = __cf_ts_number(cf_ts_node_get(arg, "timestamp"));
    else n = __cf_ts_number(arg);
    CfTsAny *out = __cf_ts_object_create(cf_ts_date_proto);
    cf_ts_hidden_field(out, "timestamp", __cf_ts_any_from_number(n));
    return out;
}
