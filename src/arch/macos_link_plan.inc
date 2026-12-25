/* The system compiler driver still chooses the SDK, deployment target and
 * runtime libraries. A dry run lets us overlap that work with compilation. */
#define LINK_PLAN_ARGS 512

typedef struct {
    char line[64 * 1024];
    char *args[LINK_PLAN_ARGS];
    bool system_library[LINK_PLAN_ARGS];
    size_t count;
} MacLinkPlan;

static const char *const s_system_libraries[] = {"System", "dl", "m", "pthread"};

static bool system_library_flag(const char *arg) {
    if (strncmp(arg, "-l", 2)) return false;
    for (size_t i = 0; i < sizeof(s_system_libraries) / sizeof(*s_system_libraries); i++)
        if (!strcmp(arg + 2, s_system_libraries[i])) return true;
    return false;
}

static bool plan_sdk_aliases(char *const args[], const char *source) {
    unsigned aliases = 0;
    for (size_t i = 1; args[i]; i++) {
        const char *a = args[i];
        if (i >= LINK_PLAN_ARGS - 2 || strpbrk(a, "\r\n")) return false;
        if (!strcmp(a, "-o")) break;  /* CFabric appends output as the last pair. */
        if (system_library_flag(a)) aliases++;
        else if (strncmp(a, "-Wl,-stack_size,", sizeof("-Wl,-stack_size,") - 1) &&
                 (a[0] == '-' || a[0] == '@' || !is_link_artifact(a))) return false;
    }
    if (aliases < 2 || cf_safe_getenv("LIBRARY_PATH") || cf_safe_getenv("LD_LIBRARY_PATH") ||
        cf_safe_getenv("DYLD_LIBRARY_PATH") || cf_safe_getenv("CCC_OVERRIDE_OPTIONS")) return false;
    struct stat input;
    return stat(source, &input) == 0 && S_ISREG(input.st_mode) && input.st_size >= (1 << 20);
}

static bool split_link_plan(MacLinkPlan *plan) {
    char *p = plan->line;
    while (*p == ' ' || *p == '\t') p++;
    while (*p && *p != '\n') {
        if (*p++ != '"' || plan->count == LINK_PLAN_ARGS - 1) return false;
        char *out = p;
        plan->args[plan->count++] = out;
        while (*p && *p != '"' && *p != '\n') {
            if (*p == '\\') {
                p++;
                if (*p != '\\' && *p != '"') return false;
            }
            *out++ = *p++;
        }
        if (*p++ != '"') return false;
        *out = 0;
        if (*p && *p != '\n' && *p != ' ' && *p != '\t') return false;
        while (*p == ' ' || *p == '\t') p++;
    }
    return plan->count != 0;
}

static bool read_link_plan(FILE *file, MacLinkPlan *plan) {
    /* Accept one quoted ld command and the driver's informational banner.
     * Any other diagnostics or commands belong to the normal driver path. */
    const char prefix[] = "InstalledDir: ";
    char installed[PATH_MAX] = "";
    bool have_command = false;
    rewind(file);
    char *line = plan->line;
    while (fgets(line, sizeof(plan->line), file)) {
        char *newline = strchr(line, '\n');
        if (!newline || have_command) return false;
        if (!strncmp(line, prefix, sizeof(prefix) - 1)) {
            *newline = 0;
            const char *directory = line + sizeof(prefix) - 1;
            if (*directory != '/' || strlen(directory) >= sizeof(installed)) return false;
            strcpy(installed, directory);
        } else if (line[0] == ' ' && line[1] == '"') {
            have_command = true;
            break;
        } else if (strncmp(line, "Apple clang version ", sizeof("Apple clang version ") - 1) &&
                   strncmp(line, "Target: ", sizeof("Target: ") - 1) &&
                   strncmp(line, "Thread model: ", sizeof("Thread model: ") - 1)) {
            return false;
        }
    }
    if (!have_command || !*installed || fgetc(file) != EOF || ferror(file) || !split_link_plan(plan))
        return false;
    char ld[PATH_MAX];
    return snprintf(ld, sizeof(ld), "%s/ld", installed) < (int)sizeof(ld) &&
           !strcmp(plan->args[0], ld);
}

static bool get_link_plan(char *const args[], MacLinkPlan *plan) {
    FILE *log = tmpfile();
    if (!log) return false;
    posix_spawn_file_actions_t actions;
    bool ok = false;
    if (fileno(log) > STDERR_FILENO && posix_spawn_file_actions_init(&actions) == 0) {
        if (!posix_spawn_file_actions_adddup2(&actions, fileno(log), STDERR_FILENO) &&
            !posix_spawn_file_actions_adddup2(&actions, fileno(log), STDOUT_FILENO) &&
            !posix_spawn_file_actions_addclose(&actions, fileno(log))) {
            char *probe[LINK_PLAN_ARGS + 1] = {"cc", "-###"};
            for (size_t i = 1; args[i]; i++) probe[i + 1] = args[i];
            pid_t pid;
            if (!posix_spawn(&pid, "/usr/bin/cc", &actions, NULL, probe, environ))
                ok = cf_wait_child(pid) && read_link_plan(log, plan);
        }
        posix_spawn_file_actions_destroy(&actions);
    }
    fclose(log);
    return ok;
}

static bool unshadowed_sdk_aliases(const char *sdk) {
    /* Stay on the default library lookup path. Check for both archives and
     * dylibs even when the SDK usually supplies only text stubs. */
    char system[PATH_MAX], path[PATH_MAX];
    if (sdk[0] != '/' || snprintf(system, sizeof(system), "%s/usr/lib/libSystem.tbd", sdk) >= (int)sizeof(system))
        return false;
    const struct { const char *root, *path; bool system_stub; } directories[] = {
        {"", "/usr/lib", false}, {"", "/usr/local/lib", false},
        {sdk, "/usr/lib", true}, {sdk, "/usr/local/lib", false},
    };
    const char *const extensions[] = {".tbd", ".dylib", ".a"};
    for (size_t i = 0; i < sizeof(s_system_libraries) / sizeof(*s_system_libraries); i++) {
        const char *name = s_system_libraries[i];
        if (snprintf(path, sizeof(path), "%s/usr/lib/lib%s.tbd", sdk, name) >= (int)sizeof(path) ||
            !same_file(path, system)) return false;
        for (size_t d = 0; d < sizeof(directories) / sizeof(*directories); d++) {
            for (size_t e = 0; e < sizeof(extensions) / sizeof(*extensions); e++) {
                if (directories[d].system_stub && e == 0) continue;
                if (snprintf(path, sizeof(path), "%s%s/lib%s%s", directories[d].root, directories[d].path,
                             name, extensions[e]) >= (int)sizeof(path)) return false;
                struct stat st;
                if (stat(path, &st) == 0 || (errno != ENOENT && errno != ENOTDIR)) return false;
            }
        }
    }
    return true;
}

static bool compact_sdk_aliases(MacLinkPlan *plan, const char *filelist, const char *output) {
    const char *sdk = NULL;
    unsigned libraries = 0;
    bool have_filelist = false, have_output = false, have_system = false;
    for (size_t i = 1; i < plan->count; i++) {
        const char *arg = plan->args[i];
        if (system_library_flag(arg)) {
            plan->system_library[i] = true;
            have_system |= !strcmp(arg, "-lSystem");
            libraries++;
        } else if (!strncmp(arg, "-L", 2)) {
            if (strcmp(arg, "-L/usr/local/lib")) return false;
        } else if (!strcmp(arg, "-platform_version")) {
            if (plan->count - i <= 3 || strcmp(plan->args[i + 1], "macos")) return false;
            i += 3;
        } else if (!strcmp(arg, "-syslibroot") || !strcmp(arg, "-filelist") ||
                   !strcmp(arg, "-o") || !strcmp(arg, "-arch") ||
                   !strcmp(arg, "-mllvm") || !strcmp(arg, "-lto_library") || !strcmp(arg, "-stack_size")) {
            if (++i == plan->count) return false;
            const char *value = plan->args[i];
            if (!strcmp(arg, "-syslibroot")) {
                if (sdk) return false;
                sdk = value;
            } else if (!strcmp(arg, "-filelist")) {
                if (have_filelist || strcmp(value, filelist)) return false;
                have_filelist = true;
            } else if (!strcmp(arg, "-o")) {
                if (have_output || strcmp(value, output)) return false;
                have_output = true;
            } else if (!strcmp(arg, "-arch") && strcmp(value, "arm64")) return false;
        } else if (strcmp(arg, "-demangle") && strcmp(arg, "-dynamic") && strcmp(arg, "-w") &&
                   strcmp(arg, "-no_warn_duplicate_libraries") &&
                   (arg[0] == '-' || !is_link_artifact(arg))) return false;
    }
    if (!have_system || libraries < 2 || !have_filelist || !have_output || !sdk || !unshadowed_sdk_aliases(sdk))
        return false;

    /* Keep the first request's position relative to objects and archives. */
    bool kept = false;
    size_t next = 1;
    for (size_t i = 1; i < plan->count; i++) {
        if (plan->system_library[i]) {
            if (!kept) plan->args[next++] = "-lSystem";
            kept = true;
        } else {
            plan->args[next++] = plan->args[i];
        }
    }
    plan->args[next] = NULL;
    return true;
}

static void run_planned_link(char **args, const char *filelist) {
    MacLinkPlan plan = {0};
    size_t count = 0;
    while (args[count]) count++;
    if (get_link_plan(args, &plan) && compact_sdk_aliases(&plan, filelist, args[count - 1])) {
        if (cf_safe_getenv("CF_LINK_TRACE")) fputs("[link] coalesced aliases for SDK libSystem\n", stderr);
        execv(plan.args[0], plan.args);
        _exit(1);  /* The driver retries and reports diagnostics. */
    }
    execv("/usr/bin/cc", args);
    _exit(1);
}
