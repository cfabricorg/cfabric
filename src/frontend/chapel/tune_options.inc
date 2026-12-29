/* CLI state stays out of normal frontend and library builds. */
typedef struct {
    bool enabled, requested, retune;
    unsigned rows, cols, batch, repeats, device, naxes;
    const char *profile_out, *axes[CH_TUNE_AXES];
} ChapelTuneOptions;

static ChapelTuneOptions ch_tune = {.repeats = 64};

static unsigned tune_number(const char *arg, bool allow_zero) {
    const char *s = strchr(arg, '=') + 1;
    char *end;
    errno = 0;
    unsigned long n = strtoul(s, &end, 10);
    if (*s < '0' || *s > '9' || *end || errno || n > INT32_MAX || (!n && !allow_zero))
        cf_die(0, "invalid GPU tuning option '%s'", arg);
    return n;
}

static bool chapel_tune_option(const char *arg, ChapelTuneOptions *t) {
    ChapelTuneOptions ignored = {0};
    if (!t) t = &ignored;
    if (!strcmp(arg, "--gpu-tune")) t->enabled = true;
    else if (!strcmp(arg, "--gpu-retune")) t->retune = true;
    else if (CF_CSTR_PREFIX(arg, "--gpu-rows=")) t->rows = tune_number(arg, false);
    else if (CF_CSTR_PREFIX(arg, "--gpu-cols=")) t->cols = tune_number(arg, false);
    else if (CF_CSTR_PREFIX(arg, "--gpu-batch=")) t->batch = tune_number(arg, false);
    else if (CF_CSTR_PREFIX(arg, "--gpu-device=")) t->device = tune_number(arg, true);
    else if (CF_CSTR_PREFIX(arg, "--gpu-repeats=")) t->repeats = tune_number(arg, false);
    else if (CF_CSTR_PREFIX(arg, "--gpu-profile-out=")) {
        if (t->profile_out || !arg[18]) cf_die(0, "expected one --gpu-profile-out file");
        t->profile_out = arg + 18;
    } else if (CF_CSTR_PREFIX(arg, "--gpu-tune-param=")) {
        if (t->naxes == CH_TUNE_AXES) cf_die(0, "too many --gpu-tune-param axes");
        t->axes[t->naxes++] = arg + 17;
    } else return false;
    t->requested = true;
    return true;
}
