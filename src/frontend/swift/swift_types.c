#include "swift_internal.h"



/* --- types --------------------------------------------------------------- */

SwProtocol *sw_new_protocol(SwiftParser *p, const char *name, int line) {
    if (p->protocol_count == SW_MAX_PROTOCOLS) sw_die(line, "too many protocols");
    int idx = p->protocol_count++;
    SwProtocol *pr = &p->protocols[idx];
    if (strlen(name) >= sizeof(pr->name)) sw_die(line, "protocol name too long");
    memset(pr, 0, sizeof(*pr));
    strcpy(pr->name, name);
    pr->type_id = sw_type_intern(p, SW_T_PROTOCOL, idx, 0);
    return pr;
}

int sw_type_intern(SwiftParser *p, SwTKind kind, int ref, int inner) {
    for (int i = 0; i < p->type_count; i++)
        if (p->types[i].kind == kind && p->types[i].ref == ref &&
            p->types[i].inner == inner)
            return i;
    if (p->type_count == SW_MAX_TYPES)
        sw_die(p->lex.t.line, "too many types (limit %d)", SW_MAX_TYPES);
    int id = p->type_count++;
    p->types[id] = (SwType){kind, ref, inner};
    return id;
}



const char *sw_scope_name(SwiftParser *p) {
    SwType scope = p->types[p->type_scope];
    if (scope.kind == SW_T_STRUCT) return p->structs[scope.ref].name;
    if (scope.kind == SW_T_ENUM) return p->enums[scope.ref].name;
    if (scope.kind == SW_T_CLASS) return p->classes[scope.ref].name;
    if (scope.kind == SW_T_ACTOR) return p->actors[scope.ref].name;
    return NULL;
}

static bool qualified_name(char *out, size_t cap, CfStr scope, CfStr name) {
    if (scope.len + 1 + name.len >= cap) return false;
    memcpy(out, scope.ptr, scope.len);
    out[scope.len] = '.';
    cf_str_terminate(out + scope.len + 1, name);
    return true;
}

void sw_static_name(char *out, size_t capacity, const char *owner, const SwToken *member) {
    if (!qualified_name(out, capacity, cf_str_cstr(owner), cf_str_cstr(member->text)))
        sw_die(member->line, "qualified name exceeds %d characters", (int)capacity - 1);
}

/* Resolve a nested type from the innermost lexical owner outwards. */
static int sw_nested_name(SwiftParser *p, const char *name, char out[SW_QUALIFIED_NAME_SIZE]) {
    const char *scope = sw_scope_name(p);
    if (!scope) return 0;
    CfStr member = cf_str_cstr(name);
    size_t len = strlen(scope);
    while (len > 0) {
        if (qualified_name(out, SW_QUALIFIED_NAME_SIZE, cf_str(scope, len), member) &&
            (sw_struct_find(p, out) || sw_enum_find(p, out) || sw_class_find(p, out) || sw_gen_type_find(p, out))) return 1;
        while (len && scope[--len] != '.') {}
    }
    return 0;
}

/* Both Foundation delegate disposition enums have consecutive NSInteger
 * values. Intern on first reference so unrelated imports add no cases. */
static void sw_session_disposition(SwiftParser *p, char *name, size_t cap) {
    SwLexer look = p->lex;
    sw_next(&look);
    if (look.t.kind != SW_ID) return;
    int auth = !strcmp(look.t.text, "AuthChallengeDisposition");
    if (!auth && strcmp(look.t.text, "ResponseDisposition")) return;
    static const char *const response[] = {"cancel", "allow", "becomeDownload", "becomeStream"};
    static const char *const challenge[] = {"useCredential", "performDefaultHandling",
                                            "cancelAuthenticationChallenge", "rejectProtectionSpace"};
    snprintf(name, cap, "URLSession.%s", auth ? "AuthChallengeDisposition" : "ResponseDisposition");
    if (!sw_enum_find(p, name)) {
        if (p->enum_count == SW_MAX_ENUMS) sw_die(look.line, "too many enums");
        int idx = p->enum_count++;
        SwEnum *en = &p->enums[idx];
        memset(en, 0, sizeof(*en));
        snprintf(en->name, sizeof(en->name), "%s", name);
        en->type_id = sw_type_intern(p, SW_T_ENUM, idx, 0);
        en->decl_line = look.line;
        en->integer_raw = 1;
        en->raw_integer_type = SW_TYPE_INT;
        en->ncases = 4;
        for (int i = 0; i < en->ncases; i++) {
            strcpy(en->cases[i].name, auth ? challenge[i] : response[i]);
            en->cases[i].value = i;
            en->cases[i].raw_bits = i;
        }
    }
    sw_next(&look);
    p->lex = look;
}

const char *sw_view_type_name(int ref) {
    return ref == 5 ? "NSSplitView" : ref == 4 ? "NSButton" : ref == 3 ? "NSTextView" : ref == 2 ? "NSScroller" : ref == 1 ? "NSVisualEffectView" : "NSView";
}

/* Leave member accesses such as .self or .rawValue for their callers. */
void sw_qualify_type(SwiftParser *p, char *name, size_t cap) {
    if (p->imports_appkit && !strcmp(name, "NSWindow") && !strcmp(p->lex.t.text, ".")) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind == SW_ID && (!strcmp(look.t.text, "StyleMask") || !strcmp(look.t.text, "Level"))) {
            snprintf(name, cap, "%s", !strcmp(look.t.text, "Level") ? "NSWindowLevel" : "NSWindowStyleMask");
            sw_next(&look);
            p->lex = look;
            return;
        }
    }
    if (p->imports_appkit && !strcmp(name, "NSApplication") && !strcmp(p->lex.t.text, ".")) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind == SW_ID && !strcmp(look.t.text, "ModalResponse")) {
            snprintf(name, cap, "NSModalResponse");
            sw_next(&look);
            p->lex = look;
            return;
        }
    }
    if (p->imports_appkit && !strcmp(name, "NSEvent") && !strcmp(p->lex.t.text, ".")) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind == SW_ID && (!strcmp(look.t.text, "ModifierFlags") || !strcmp(look.t.text, "Phase"))) {
            snprintf(name, cap, "%s", !strcmp(look.t.text, "Phase") ? "NSEventPhase" : "NSEventModifierFlags");
            sw_next(&look);
            p->lex = look;
            return;
        }
    }
    if (p->imports_appkit && !strcmp(name, "NSScroller") && !strcmp(p->lex.t.text, ".")) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind == SW_ID && !strcmp(look.t.text, "Style")) {
            snprintf(name, cap, "NSScroller.Style");
            sw_next(&look);
            p->lex = look;
            return;
        }
    }
    if (p->imports_foundation && !strcmp(name, "Foundation") && sw_accept_sym(p, ".")) {
        if (p->lex.t.kind != SW_ID || strlen(p->lex.t.text) >= cap)
            sw_die(p->lex.t.line, "expected a Foundation type name");
        strcpy(name, p->lex.t.text);
        sw_next(&p->lex);
    }
    if (p->imports_foundation && cf_target_darwin() && !strcmp(name, "URLSession") &&
        p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")) {
        sw_session_disposition(p, name, cap);
        return;
    }
    char nested[SW_QUALIFIED_NAME_SIZE];
    if (sw_nested_name(p, name, nested)) snprintf(name, cap, "%s", nested);
    while ((sw_struct_find(p, name) || sw_enum_find(p, name) || sw_actor_find(p, name) || sw_class_find(p, name)) &&
           p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind != SW_ID || snprintf(nested, sizeof(nested), "%s.%s", name, look.t.text) >= SW_QUALIFIED_NAME_SIZE ||
            !(sw_struct_find(p, nested) || sw_enum_find(p, nested) || sw_class_find(p, nested) || sw_gen_type_find(p, nested))) break;
        snprintf(name, cap, "%s", nested);
        sw_next(&look);
        p->lex = look;
    }
}

/* Only unqualified references inherit aliases from lexical parents.
 * Explicit member lookup and associated-type inference stay local. */
static int sw_lexical_alias(SwiftParser *p, const char *name) {
    int alias = sw_find_alias_type(p, p->type_scope, name);
    if (alias >= 0 || p->type_scope < 0) return alias;
    const char *scope = sw_scope_name(p);
    if (!scope || !strchr(scope, '.')) return -1;
    char parent[SW_QUALIFIED_NAME_SIZE];
    snprintf(parent, sizeof(parent), "%s", scope);
    char *dot;
    while ((dot = strrchr(parent, '.'))) {
        *dot = 0;
        SwStruct *sd = sw_struct_find(p, parent);
        SwEnum *en = sw_enum_find(p, parent);
        SwClass *cd = sw_class_find(p, parent);
        SwActor *ac = sw_actor_find(p, parent);
        int owner = sd ? sd->type_id : en ? en->type_id : cd ? cd->type_id : ac ? ac->type_id : -1;
        alias = sw_find_alias_type(p, owner, name);
        if (alias >= 0) return alias;
    }
    return -1;
}

int sw_named_type(SwiftParser *p, const char *name) {
    for (unsigned i = p->var_count; i > 0; i--) {
        SwVar *binding = &p->vars[i - 1];
        if (binding->local_type && !strcmp(binding->name, name)) return binding->local_type;
    }
    int alias = sw_lexical_alias(p, name);
    if (alias >= 0) return alias;
    char scoped[SW_QUALIFIED_NAME_SIZE];
    if (sw_nested_name(p, name, scoped)) name = scoped;
    if (!strcmp(name, "FloatingPointRoundingRule") && !sw_enum_find(p, name)) {
        static const char *const rules[] = {"toNearestOrAwayFromZero", "toNearestOrEven", "up", "down",
                                            "towardZero", "awayFromZero"};
        if (p->enum_count == SW_MAX_ENUMS) sw_die(p->lex.t.line, "too many enums");
        int idx = p->enum_count++;
        SwEnum *en = &p->enums[idx];
        memset(en, 0, sizeof(*en));
        strcpy(en->name, name);
        en->type_id = sw_type_intern(p, SW_T_ENUM, idx, 0);
        en->equatable = 1;
        en->ncases = sizeof(rules) / sizeof(*rules);
        for (int i = 0; i < en->ncases; i++) {
            strcpy(en->cases[i].name, rules[i]);
            en->cases[i].value = i;
        }
        return en->type_id;
    }
    if (p->imports_foundation && !strcmp(name, "ComparisonResult") && !sw_enum_find(p, name)) {
        if (p->enum_count == SW_MAX_ENUMS) sw_die(p->lex.t.line, "too many enums");
        int idx = p->enum_count++;
        SwEnum *en = &p->enums[idx];
        memset(en, 0, sizeof(*en));
        strcpy(en->name, name);
        en->type_id = sw_type_intern(p, SW_T_ENUM, idx, 0);
        en->integer_raw = en->equatable = 1;
        en->raw_integer_type = SW_TYPE_INT;
        en->ncases = 3;
        const char *names[] = {"orderedAscending", "orderedSame", "orderedDescending"};
        for (int i = 0; i < 3; i++) {
            strcpy(en->cases[i].name, names[i]);
            en->cases[i].value = i - 1;
            en->cases[i].raw_bits = i - 1;
        }
        return en->type_id;
    }
    if (!strcmp(name, "Int") || (p->imports_foundation && !strcmp(name, "NSInteger")))
        return SW_TYPE_INT;
    if (!strcmp(name, "Any")) return sw_type_intern(p, SW_T_ANY, 0, 0);
    if (!(g_cf.cli_flags & CLI_VERILOG) && (!strcmp(name, "UnsafeRawPointer") ||
        !strcmp(name, "UnsafeMutableRawPointer")))
        return sw_type_intern(p, SW_T_RAW_POINTER, !strcmp(name, "UnsafeMutableRawPointer"), 0);
    if ((!strcmp(name, "UnsafeRawBufferPointer") || !strcmp(name, "UnsafeMutableRawBufferPointer")) &&
        !(g_cf.cli_flags & CLI_VERILOG))
        return sw_type_intern(p, SW_T_RAW_BUFFER, !strcmp(name, "UnsafeMutableRawBufferPointer"), 0);
    if (!strcmp(name, "OpaquePointer") && !(g_cf.cli_flags & CLI_VERILOG))
        return sw_type_intern(p, SW_T_OPAQUE_POINTER, 0, 0);
    if ((p->imports_foundation || p->imports_dispatch) && cf_target_darwin() &&
        (!strcmp(name, "DispatchSourceTimer") || !strcmp(name, "DispatchSourceRead")))
        return sw_type_intern(p, SW_T_TIMER, !strcmp(name, "DispatchSourceRead"), 0);
    if ((p->imports_foundation || p->imports_dispatch) && cf_target_darwin() && !strcmp(name, "DispatchWorkItem"))
        return sw_type_intern(p, SW_T_WORK_ITEM, 0, 0);
    if ((p->imports_foundation || p->imports_dispatch) && cf_target_darwin() && !strcmp(name, "DispatchQueue"))
        return sw_type_intern(p, SW_T_QUEUE, 0, 0);
    if (p->imports_foundation && !strcmp(name, "Pipe"))
        return sw_type_intern(p, SW_T_PIPE, 0, 0);
    if (p->imports_foundation && cf_target_darwin() && !strcmp(name, "NSRegularExpression"))
        return sw_type_intern(p, SW_T_NS_REGEX, 0, 0);
    if (p->imports_foundation && cf_target_darwin() && !strcmp(name, "FileManager"))
        return sw_type_intern(p, SW_T_FILE_MANAGER, 0, 0);
    if (p->imports_foundation && !strcmp(name, "Process"))
        return sw_type_intern(p, SW_T_PROCESS, 0, 0);
    if (p->imports_foundation && cf_target_darwin() && !strcmp(name, "URLAuthenticationChallenge"))
        return sw_type_intern(p, SW_T_URL_CHALLENGE, 0, 0);
    if (p->imports_foundation && cf_target_darwin() && !strcmp(name, "URLCredential"))
        return sw_type_intern(p, SW_T_URL_CREDENTIAL, 0, 0);
    if (p->imports_foundation && cf_target_darwin() && !strcmp(name, "URLSessionTask"))
        return sw_type_intern(p, SW_T_URL_TASK, 0, 0);
    if (p->imports_foundation && cf_target_darwin() && !strcmp(name, "URLSessionDataTask"))
        return sw_type_intern(p, SW_T_URL_DATA_TASK, 0, 0);
    if (p->imports_foundation && cf_target_darwin() && !strcmp(name, "URLSessionConfiguration"))
        return sw_type_intern(p, SW_T_SESSION_CONFIGURATION, 0, 0);
    if (p->imports_foundation && cf_target_darwin() && !strcmp(name, "URLSession"))
        return sw_type_intern(p, SW_T_URL_SESSION, 0, 0);
    if (p->imports_foundation && cf_target_darwin() && !strcmp(name, "CocoaError"))
        return sw_type_intern(p, SW_T_COCOA_ERROR, 0, 0);
    if (p->imports_foundation && cf_target_darwin() && !strcmp(name, "NSError"))
        return sw_type_intern(p, SW_T_NS_ERROR, 0, 0);
    if (p->imports_foundation && cf_target_darwin() && !strcmp(name, "URLError"))
        return sw_type_intern(p, SW_T_URL_ERROR, 0, 0);
    if (p->imports_foundation && cf_target_darwin() && !strcmp(name, "HTTPURLResponse"))
        return sw_type_intern(p, SW_T_HTTP_RESPONSE, 0, 0);
    if (p->imports_foundation && !strcmp(name, "URLResponse"))
        return sw_type_intern(p, SW_T_URL_RESPONSE, 0, 0);
    if (p->imports_os && !strcmp(name, "Logger")) return sw_type_intern(p, SW_T_LOGGER, 0, 0);
    if (p->imports_metalkit && !strcmp(name, "MTKTextureLoader")) return sw_type_intern(p, SW_T_MTK_LOADER, 0, 0);
    if (p->imports_metal && !strcmp(name, "MTLBuffer")) return sw_type_intern(p, SW_T_MTL_BUFFER, 0, 0);
    if (p->imports_metal && !strcmp(name, "MTLDevice")) return sw_type_intern(p, SW_T_MTL_DEVICE, 0, 0);
    if (p->imports_metal && !strcmp(name, "MTLTexture")) return sw_type_intern(p, SW_T_MTL_TEXTURE, 0, 0);
    if (p->imports_metal && !strcmp(name, "MTLTextureDescriptor")) return sw_type_intern(p, SW_T_MTL_DESCRIPTOR, 0, 0);
    if (p->imports_coretext && !strcmp(name, "CTFontTableTag"))
        return sw_type_intern(p, SW_T_UINT32, 0, 0);
    if (p->imports_graphics && !strcmp(name, "CGGlyph"))
        return sw_type_intern(p, SW_T_UINT16, 0, 0);
    if (p->imports_coretext && !strcmp(name, "CFArray"))
        return sw_type_intern(p, SW_T_CF_ARRAY, 0, 0);
    if (p->imports_corevideo && !strcmp(name, "CVDisplayLink"))
        return sw_type_intern(p, SW_T_CV_DISPLAY_LINK, 0, 0);
    if (p->imports_corevideo && !strcmp(name, "CVReturn"))
        return sw_type_intern(p, SW_T_INT32, 0, 0);
    if (p->imports_graphics && !strcmp(name, "CGDirectDisplayID"))
        return sw_type_intern(p, SW_T_UINT32, 0, 0);
    if (p->imports_appkit && !strcmp(name, "NSColor"))
        return sw_type_intern(p, SW_T_NS_COLOR, 0, 0);
    if ((p->imports_appkit && !strcmp(name, "NSFont")) || (p->imports_coretext && !strcmp(name, "CTFont")))
        return sw_type_intern(p, SW_T_NS_FONT, 0, 0);
    if (p->imports_foundation && !strcmp(name, "NSObjectProtocol")) return sw_type_intern(p, SW_T_NS_OBJECT_PROTOCOL, 0, 0);
    if (p->imports_appkit && !strcmp(name, "NSCursor")) return sw_type_intern(p, SW_T_NS_CURSOR, 0, 0);
    if (p->imports_appkit && !strcmp(name, "NSDraggingInfo")) return sw_type_intern(p, SW_T_NS_DRAG_INFO, 0, 0);
    if (p->imports_appkit && !strcmp(name, "NSPasteboard")) return sw_type_intern(p, SW_T_NS_PASTEBOARD, 0, 0);
    if (p->imports_appkit && !strcmp(name, "NSAlert")) return sw_type_intern(p, SW_T_NS_ALERT, 0, 0);
    if (p->imports_appkit && !strcmp(name, "NSMenuItem")) return sw_type_intern(p, SW_T_NS_MENU_ITEM, 0, 0);
    if (p->imports_appkit && !strcmp(name, "NSResponder")) return sw_type_intern(p, SW_T_NS_RESPONDER, 0, 0);
    if (p->imports_graphics && !strcmp(name, "CGContext")) return sw_type_intern(p, SW_T_CG_CONTEXT, 0, 0);
    if (p->imports_appkit && !strcmp(name, "NSGraphicsContext")) return sw_type_intern(p, SW_T_NS_CONTEXT, 0, 0);
    if (p->imports_appkit && !strcmp(name, "NSBezierPath")) return sw_type_intern(p, SW_T_NS_PATH, 0, 0);
    if (p->imports_appkit && !strcmp(name, "NSImage")) return sw_type_intern(p, SW_T_NS_IMAGE, 0, 0);
    if (p->imports_appkit && !strcmp(name, "NSScreen")) return sw_type_intern(p, SW_T_NS_SCREEN, 0, 0);
    if (p->imports_appkit && !strcmp(name, "NSWindow")) return sw_type_intern(p, SW_T_NS_WINDOW, 0, 0);
    if (p->imports_appkit && !strcmp(name, "NSEvent")) return sw_type_intern(p, SW_T_NS_EVENT, 0, 0);
    if (p->imports_appkit && !strcmp(name, "NSApplication"))
        return sw_type_intern(p, SW_T_NS_APPLICATION, 0, 0);
    if (p->imports_uniform_types && !strcmp(name, "UTType"))
        return sw_type_intern(p, SW_T_UT_TYPE, 0, 0);
    if (p->imports_foundation && !strcmp(name, "UserDefaults"))
        return sw_type_intern(p, SW_T_USER_DEFAULTS, 0, 0);
    if (p->imports_notifications && !strcmp(name, "UNNotificationSettings"))
        return sw_type_intern(p, SW_T_NOTIFICATION_SETTINGS, 0, 0);
    if (p->imports_notifications && (!strcmp(name, "UNNotificationTrigger") || !strcmp(name, "UNCalendarNotificationTrigger")))
        return sw_type_intern(p, SW_T_NOTIFICATION_TRIGGER, 0, 0);
    if (p->imports_foundation && !strcmp(name, "DateComponents"))
        return sw_type_intern(p, SW_T_DATE_COMPONENTS, 0, 0);
    if (p->imports_notifications && !strcmp(name, "UNMutableNotificationContent"))
        return sw_type_intern(p, SW_T_NOTIFICATION_CONTENT, 0, 0);
    if (p->imports_notifications && !strcmp(name, "UNUserNotificationCenter"))
        return sw_type_intern(p, SW_T_NOTIFICATION_CENTER, 0, 0);
    if (p->imports_foundation && !strcmp(name, "ObjCBool"))
        return sw_type_intern(p, SW_T_OBJC_BOOL, 0, 0);
    if (p->imports_foundation && !strcmp(name, "NSNull"))
        return sw_type_intern(p, SW_T_NSNULL, 0, 0);
    if (!strcmp(name, "Encoder")) return sw_type_intern(p, SW_T_ENCODER, 0, 0);
    if (!strcmp(name, "Decoder")) return sw_type_intern(p, SW_T_DECODER, 0, 0);
    if (p->imports_foundation && !strcmp(name, "JSONDecoder"))
        return sw_type_intern(p, SW_T_JSON_DECODER, 0, 0);
    if (p->imports_foundation && !strcmp(name, "JSONEncoder"))
        return sw_type_intern(p, SW_T_JSON_ENCODER, 0, 0);
    if (p->imports_foundation && !strcmp(name, "Data"))
        return sw_type_intern(p, SW_T_DATA, 0, 0);
    if (p->imports_foundation && !strcmp(name, "InputStream"))
        return sw_type_intern(p, SW_T_INPUT_STREAM, 0, 0);
    if (p->imports_foundation && !strcmp(name, "FileHandle"))
        return sw_type_intern(p, SW_T_FILE_HANDLE, 0, 0);
    if (p->imports_foundation && !strcmp(name, "URLRequest"))
        return sw_type_intern(p, SW_T_URL_REQUEST, 0, 0);
    if ((p->imports_foundation && !strcmp(name, "URL")) || (p->imports_coretext && !strcmp(name, "CFURL")))
        return sw_type_intern(p, SW_T_URL, 0, 0);
    if (p->imports_foundation && !strcmp(name, "DateInterval")) return sw_type_intern(p, SW_T_DATE_INTERVAL, 0, 0);
    if (p->imports_foundation && !strcmp(name, "ISO8601DateFormatter")) return sw_type_intern(p, SW_T_DATE_FORMATTER, 1, 0);
    if (p->imports_foundation && !strcmp(name, "DateFormatter")) return sw_type_intern(p, SW_T_DATE_FORMATTER, 0, 0);
    if (p->imports_foundation && !strcmp(name, "TimeZone")) return sw_type_intern(p, SW_T_TIME_ZONE, 0, 0);
    if (p->imports_foundation && !strcmp(name, "Locale")) return sw_type_intern(p, SW_T_LOCALE, 0, 0);
    if (p->imports_foundation && !strcmp(name, "Calendar")) return sw_type_intern(p, SW_T_CALENDAR, 0, 0);
    if (p->imports_foundation && !strcmp(name, "Date"))
        return sw_type_intern(p, SW_T_DATE, 0, 0);
    if (p->imports_foundation && !strcmp(name, "TimeInterval")) return SW_TYPE_DOUBLE;
    if (p->imports_quartzcore && !strcmp(name, "CALayer")) return sw_type_intern(p, SW_T_CA_LAYER, 0, 0);
    if (p->imports_quartzcore && !strcmp(name, "CAMetalLayer")) return sw_type_intern(p, SW_T_CA_LAYER, 1, 0);
    if (p->imports_appkit && !strcmp(name, "NSPoint")) return sw_named_type(p, "CGPoint");
    if (p->imports_appkit && !strcmp(name, "NSRect")) return sw_named_type(p, "CGRect");
    if (p->imports_appkit && !strcmp(name, "NSSize")) return sw_named_type(p, "CGSize");
    if (p->imports_appkit && !strcmp(name, "NSSplitView")) return sw_type_intern(p, SW_T_NS_VIEW, 5, 0);
    if (p->imports_appkit && !strcmp(name, "NSButton")) return sw_type_intern(p, SW_T_NS_VIEW, 4, 0);
    if (p->imports_appkit && !strcmp(name, "NSTextView")) return sw_type_intern(p, SW_T_NS_VIEW, 3, 0);
    if (p->imports_appkit && !strcmp(name, "NSScroller")) return sw_type_intern(p, SW_T_NS_VIEW, 2, 0);
    if (p->imports_appkit && !strcmp(name, "NSVisualEffectView")) return sw_type_intern(p, SW_T_NS_VIEW, 1, 0);
    if (p->imports_appkit && !strcmp(name, "NSView")) return sw_type_intern(p, SW_T_NS_VIEW, 0, 0);
    if (p->imports_foundation && cf_target_darwin()) {
        if (!strcmp(name, "NSCoder")) return sw_type_intern(p, SW_T_NS_CODER, 0, 0);
        if (!strcmp(name, "NSKeyedArchiver")) return sw_type_intern(p, SW_T_NS_CODER, 1, 0);
        if (!strcmp(name, "NSKeyedUnarchiver")) return sw_type_intern(p, SW_T_NS_CODER, 2, 0);
    }
    if (p->imports_foundation && !strcmp(name, "NSMutableAttributedString")) return sw_type_intern(p, SW_T_ATTRIBUTED_STRING, 1, 0);
    if (p->imports_foundation && !strcmp(name, "NSAttributedString")) return sw_type_intern(p, SW_T_ATTRIBUTED_STRING, 0, 0);
    if (p->imports_foundation && !strcmp(name, "CodingUserInfoKey"))
        return sw_type_intern(p, SW_T_USER_INFO_KEY, 0, 0);
    if (p->imports_foundation && !strcmp(name, "UUID"))
        return sw_type_intern(p, SW_T_UUID, 0, 0);
    if (p->imports_foundation && !strcmp(name, "URLComponents"))
        return sw_type_intern(p, SW_T_URL_COMPONENTS, 0, 0);
    if (p->imports_foundation && !strcmp(name, "NSMutableString"))
        return sw_type_intern(p, SW_T_MUTABLE_STRING, 0, 0);
    if ((p->imports_foundation && !strcmp(name, "NSString")) || (p->imports_power && !strcmp(name, "CFString")))
        return sw_type_intern(p, SW_T_NSSTRING, 0, 0);
    if (p->imports_foundation && (!strcmp(name, "NSLock") || !strcmp(name, "NSRecursiveLock")))
        return sw_type_intern(p, SW_T_LOCK, !strcmp(name, "NSRecursiveLock"), 0);
    if (!strcmp(name, "Float")) return SW_TYPE_FLOAT;
    if (p->imports_foundation && !strcmp(name, "CFTimeInterval")) return SW_TYPE_DOUBLE;
    if (!strcmp(name, "Double") || (p->imports_graphics && !strcmp(name, "CGFloat"))) return SW_TYPE_DOUBLE;
    if (cf_target_darwin() && (p->imports_foundation || p->imports_darwin)) {
        if (!strcmp(name, "pid_t")) return sw_type_intern(p, SW_T_INT32, 0, 0);
        if (!strcmp(name, "mode_t")) return sw_type_intern(p, SW_T_UINT16, 0, 0);
    }
    if (!strcmp(name, "UInt16")) return sw_type_intern(p, SW_T_UINT16, 0, 0);
    if (!strcmp(name, "CChar") || !strcmp(name, "Int8")) return sw_type_intern(p, SW_T_C_CHAR, 0, 0);
    if (!strcmp(name, "UInt8")) return sw_type_intern(p, SW_T_UINT8, 0, 0);
    if (!strcmp(name, "Duration")) return sw_type_intern(p, SW_T_DURATION, 0, 0);
    if (!strcmp(name, "Int64")) return sw_type_intern(p, SW_T_INT64, 0, 0);
    if (!strcmp(name, "Int32")) return sw_type_intern(p, SW_T_INT32, 0, 0);
    if (!strcmp(name, "UInt32") || (p->imports_power &&
        (!strcmp(name, "IOPMAssertionID") || !strcmp(name, "IOPMAssertionLevel"))))
        return sw_type_intern(p, SW_T_UINT32, 0, 0);
    if (!strcmp(name, "UInt64") || !strcmp(name, "UInt")) return sw_type_intern(p, SW_T_UINT64, 0, 0);
    if (!strcmp(name, "Hasher")) return sw_type_intern(p, SW_T_HASHER, 0, 0);
    if (!strcmp(name, "Bool")) return SW_TYPE_BOOL;
    if (!strcmp(name, "String")) return SW_TYPE_STRING;
    if (!strcmp(name, "Substring")) return sw_type_intern(p, SW_T_SUBSTRING, 0, 0);
    if (p->imports_foundation && !strcmp(name, "CharacterSet")) return sw_type_intern(p, SW_T_CHARACTER_SET, 0, 0);
    if (p->imports_foundation && cf_target_darwin() && !strcmp(name, "Selector")) return sw_type_intern(p, SW_T_SELECTOR, 0, 0);
    if ((p->imports_foundation || p->imports_dispatch) && cf_target_darwin() && !strcmp(name, "DispatchTime"))
        return sw_type_intern(p, SW_T_DISPATCH_TIME, 0, 0);
    if (!strcmp(name, "ObjectIdentifier")) return sw_type_intern(p, SW_T_OBJECT_ID, 0, 0);
    if (!strcmp(name, "UnicodeScalar")) return sw_type_intern(p, SW_T_SCALAR, 0, 0);
    if (!strcmp(name, "Character")) return sw_type_intern(p, SW_T_CHARACTER, 0, 0);
    SwEnum *named_enum = sw_enum_find(p, name);
    if (named_enum) return named_enum->type_id;
    for (int i = 0; i < p->struct_count; i++)
        if (!strcmp(p->structs[i].name, name)) return p->structs[i].type_id;
    for (int i = 0; i < p->class_count; i++)
        if (!strcmp(p->classes[i].name, name)) return p->classes[i].type_id;
    for (int i = 0; i < p->protocol_count; i++)
        if (!strcmp(p->protocols[i].name, name)) return p->protocols[i].type_id;
    if (p->imports_foundation && (!strcmp(name, "LocalizedError") ||
        (cf_target_darwin() && sw_delegate_protocol(name))))
        return sw_protocol_requirement(p, name, p->lex.line)->type_id;
    if (!strcmp(name, "Sendable")) {
        SwProtocol *pr = sw_protocol_find(p, name);
        return (pr ? pr : sw_new_protocol(p, name, p->lex.line))->type_id;
    }
    if (!strcmp(name, "Error")) return sw_protocol_requirement(p, name, p->lex.line)->type_id;
    for (int i = 0; i < p->actor_count; i++)
        if (!strcmp(p->actors[i].name, name)) return p->actors[i].type_id;
    for (int i = 0; i < p->module_alias_count; i++)
        if (!strcmp(p->module_alias_names[i], name)) return p->module_alias_types[i];
    return -1;
}

int sw_type_lookup(SwiftParser *p, const char *name, int line) {
    int saved = p->lex.t.line;
    p->lex.t.line = line;
    int type = sw_named_type(p, name);
    const char *dot = type < 0 ? strrchr(name, '.') : NULL;
    if (dot && dot != name && dot - name < SW_QUALIFIED_NAME_SIZE) {
        char owner[SW_QUALIFIED_NAME_SIZE];
        memcpy(owner, name, dot - name);
        owner[dot - name] = 0;
        type = sw_find_alias_type(p, sw_named_type(p, owner), dot + 1);
    }
    p->lex.t.line = saved;
    if (type < 0) sw_die(line, "unknown type '%s'", name);
    return type;
}



int sw_type_nvals(SwiftParser *p, int type) {
    if (type < 0) return 1;
    SwType *t = &p->types[type];
    if (t->kind == SW_T_PARAM_LIST)
        return sw_type_nvals(p, t->ref) + sw_type_nvals(p, t->inner);
    if (t->kind == SW_T_REGEX) return 0; /* The literal is known at compile time. */
    if (t->kind == SW_T_PARAM || t->kind == SW_T_ASSOC ||
        t->kind == SW_T_ASSOC_PARAM)
        return 1;
    if (t->kind == SW_T_STRUCT) {
        SwStruct *sd = &p->structs[t->ref];
        if (sd->pending_layout) sw_layout_struct(p, sd);
        return sd->total_nvals;
    }
    if (t->kind == SW_T_OPTIONAL || t->kind == SW_T_EFFECT_RESULT) {
        int n = sw_type_nvals(p, t->inner);
        if (n >= SW_MAX_WIRES) sw_die(p->lex.t.line, "tagged payload exceeds the flattened wire limit");
        return 1 + n;
    }
    if (t->kind == SW_T_URL_ERROR) return 3; /* code, localized description */
    if (t->kind == SW_T_NS_ERROR) return 5; /* also domain */
    if (t->kind == SW_T_ANY) return 3; /* concrete tag, inline payload or arena pointer */
    if (t->kind == SW_T_PROTOCOL) return 2;
    if (t->kind == SW_T_ENUM) {
        SwEnum *en = &p->enums[t->ref];
        if (en->pending_layout) sw_layout_enum(p, en);
        return en->has_payload ? 1 + en->payload_nvals : 1;
    }
    if (t->kind == SW_T_TEXT_RANGE) return 4;
    if (t->kind == SW_T_RAW_BUFFER) return 2;
    if (t->kind == SW_T_ARRAY || t->kind == SW_T_RANGE || t->kind == SW_T_REVERSED_RANGE || t->kind == SW_T_DICT || t->kind == SW_T_VALUES || t->kind == SW_T_KEYS || t->kind == SW_T_ENUMERATED || t->kind == SW_T_LAZY_COMPACT || t->kind == SW_T_REVERSED_ARRAY) return 2;
    if (t->kind == SW_T_DATE_INTERVAL || t->kind == SW_T_SESSION_BYTES) return 2;
    if (t->kind == SW_T_STRIDE || t->kind == SW_T_VALUE_SLICE || t->kind == SW_T_STRING_INDICES) return 3; /* base, endIndex, startIndex */
    if (t->kind == SW_T_FS_PATH) return 2;
    if (t->kind == SW_T_URL || (t->kind == SW_T_URL_REQUEST && !sw_objc_kind(t->kind))) return 3; /* path or serialized URL, byte count, flags */
    if (t->kind == SW_T_SCALAR || t->kind == SW_T_SCALAR_VIEW ||
        t->kind == SW_T_SCALAR_ARRAY || t->kind == SW_T_SCALAR_SLICE) return 2;
    if (t->kind == SW_T_UNKEYED_DECODING) return 2;
    if (t->kind == SW_T_DECODER && p->json_user_info) return 2;
    if (t->kind == SW_T_DECODER || t->kind == SW_T_SINGLE_DECODING)
        return cf_target_darwin() && !(g_cf.cli_flags & CLI_VERILOG) ? 1 : 2;
    if (t->kind == SW_T_UT_TYPE) return 2; /* identifier string */
    if (t->kind == SW_T_CHARACTER_SET || t->kind == SW_T_STRING || t->kind == SW_T_SUBSTRING || t->kind == SW_T_CHARACTER || t->kind == SW_T_UUID || t->kind == SW_T_USER_INFO_KEY || t->kind == SW_T_PASTEBOARD_TYPE || t->kind == SW_T_ATTRIBUTE_KEY || t->kind == SW_T_UTF8 || t->kind == SW_T_DATA || t->kind == SW_T_NSSTRING || t->kind == SW_T_VALUE_ARRAY || t->kind == SW_T_SET) return 2;
    return 1;
}



int sw_is_option_set(SwiftParser *p, int type) {
    return sw_is_struct(p, type) && p->structs[p->types[type].ref].option_set;
}

int sw_is_struct(SwiftParser *p, int type) {
    return type >= 0 && p->types[type].kind == SW_T_STRUCT;
}



int sw_is_class(SwiftParser *p, int type) {
    return type >= 0 && p->types[type].kind == SW_T_CLASS;
}



int sw_is_protocol(SwiftParser *p, int type) {
    return type >= 0 && p->types[type].kind == SW_T_PROTOCOL;
}



int sw_is_bool(SwiftParser *p, int type) {
    return type >= 0 && p->types[type].kind == SW_T_BOOL;
}



int sw_is_optional(SwiftParser *p, int type) {
    return type >= 0 && p->types[type].kind == SW_T_OPTIONAL;
}



int sw_is_enum(SwiftParser *p, int type) {
    return type >= 0 && p->types[type].kind == SW_T_ENUM;
}



int sw_is_actor(SwiftParser *p, int type) {
    return type >= 0 && p->types[type].kind == SW_T_ACTOR;
}



int sw_is_array(SwiftParser *p, int type) {
    return type >= 0 && p->types[type].kind == SW_T_ARRAY;
}



int sw_is_range(SwiftParser *p, int type) {
    return type >= 0 && p->types[type].kind == SW_T_RANGE;
}



int sw_is_string(SwiftParser *p, int type) {
    return type >= 0 && p->types[type].kind == SW_T_STRING;
}



uint32_t sw_ensure_field_arena(SwiftParser *p) {
    /* The bump allocator is single-writer. Actor handlers may run while
     * main is still copying the arguments of the next queued message. */
    int actor = !!p->in_actor_method;
    if (!p->field_arena_ready[actor]) {
        uint32_t size = 8u + (uint32_t)SW_FIELD_ARENA_WORDS * 8u;
        const char *name = actor ? "__cf_swift_actor_fields" : "__cf_swift_field_arena";
        p->field_arena_off[actor] = sw_global_alloc(p, name, size, 8, (CType){.base = TY_I64});
        p->field_arena_ready[actor] = 1;
    }
    return p->field_arena_off[actor];
}



/* S12: walk any chain of optionals down to a String or [Int] leaf. The
 * flattened value is [tag0, tag1, ..., pointer, count], so a chain with d
 * optional levels has d tag wires followed by the two aggregate wires. */
int sw_optional_aggregate_leaf(SwiftParser *p, int type) {
    int t = type;
    int depth = 0;
    while (t >= 0 && sw_is_optional(p, t)) {
        depth++;
        t = p->types[t].inner;
    }
    if (depth == 0) return -1;
    if (sw_is_string(p, t) || sw_is_array(p, t)) return t;
    return -1;
}



/* All optional tags on the live path are true; used to mask pointer/count
 * payload copies for arbitrary optional nesting. */
uint16_t sw_optional_safe_count_wires(SwiftParser *p, int type,
                                               SwVal value, int line) {
    int n = sw_type_nvals(p, type);
    int tags = n - 2;
    if (tags < 1 || value.n != n)
        sw_die(line, "optional aggregate has the wrong shape");
    uint16_t active = sw_const(1);
    for (int i = 0; i < tags; i++)
        active = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, active,
                         value.w[i], WIRE_NONE, 0);
    return sw_node(OP_MUX, FLAG_PURE, 0, value.w[n - 1], sw_const(0),
                   active, 0);
}



uint16_t sw_optional_safe_count_slots(SwiftParser *p, int type,
                                               SwVar *v, int line) {
    int n = sw_type_nvals(p, type);
    int tags = n - 2;
    if (tags < 1 || v->n != n)
        sw_die(line, "optional aggregate variable has the wrong shape");
    uint16_t active = sw_const(1);
    for (int i = 0; i < tags; i++)
        active = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, active,
                         sw_read_slot(v->slots[i]), WIRE_NONE, 0);
    return sw_node(OP_MUX, FLAG_PURE, 0, sw_read_slot(v->slots[n - 1]),
                   sw_const(0), active, 0);
}



/* S11a: materialize a String/[Int] payload pair (or an optional payload) into
 * an immutable field-arena block. */
SwVal sw_materialize_field_payload(SwiftParser *p, SwVal value, int type,
                                          int line) {
    if (value.n != 2) sw_die(line, "aggregate field has the wrong shape");
    uint16_t count = value.w[1];
    uint16_t dst = sw_field_arena_alloc_words(p, count, line);
    sw_array_copy_dynamic(p, dst, value.w[0], count, line);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = type;
    out.n = 2;
    out.w[0] = dst;
    out.w[1] = count;
    return out;
}



/* S10a/S10b/S11a: aggregate field values live in immutable arena blocks. Every
 * construction/assignment into a String/array field (or an optional holding
 * one) materializes a fresh block holding only the live count, so copied
 * structs/enums can share the block safely until a field write replaces the
 * pointer. */
SwVal sw_copy_aggregate_field(SwiftParser *p, SwVal value, int type,
                                     int line) {
    if (sw_is_string(p, type) || sw_is_array(p, type))
        return sw_materialize_field_payload(p, value, type, line);
    int leaf = sw_optional_aggregate_leaf(p, type);
    if (leaf < 0) return value;
    int n = sw_type_nvals(p, type);
    int tags = n - 2;
    if (value.n != n)
        sw_die(line, "optional aggregate field has the wrong shape");
    uint16_t count = sw_optional_safe_count_wires(p, type, value, line);
    SwVal payload;
    memset(&payload, 0, sizeof(payload));
    payload.type = leaf;
    payload.n = 2;
    payload.w[0] = value.w[n - 2];
    payload.w[1] = count;
    SwVal mat = sw_materialize_field_payload(p, payload, leaf, line);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = type;
    out.n = n;
    for (int i = 0; i < tags; i++) out.w[i] = value.w[i];
    out.w[n - 2] = mat.w[0];
    out.w[n - 1] = count;
    return out;
}



/* S9a/S9b/S11a: String, [Int] and optional String/[Int] method parameters get
 * private bounded copies at entry, like free-function parameters. */
void sw_copy_value_param(SwiftParser *p, SwVar *v, int type, int line) {
    if (sw_is_array(p, type)) {
        uint32_t off = sw_array_alloc_site(p, SW_MAX_ARRAY, "array parameter",
                                           line);
        uint16_t src = sw_read_slot(v->slots[0]);
        uint16_t count = sw_read_slot(v->slots[1]);
        uint16_t dst = sw_glob_addr(off);
        sw_array_copy_dynamic(p, dst, src, count, line);
        sw_write_slot(v->slots[0], dst);
        return;
    }
    if (sw_is_string(p, type)) {
        uint32_t off = sw_string_alloc_site(p, p->string_limit, "string parameter",
                                            line);
        uint16_t src = sw_read_slot(v->slots[0]);
        uint16_t len = sw_read_slot(v->slots[1]);
        uint16_t dst = sw_glob_addr(off);
        dst = sw_string_buffer(p, dst, len, line);
        sw_array_copy_dynamic(p, dst, src, len, line);
        sw_write_slot(v->slots[0], dst);
        return;
    }
    int leaf = sw_optional_aggregate_leaf(p, type);
    if (leaf >= 0) {
        int n = sw_type_nvals(p, type);
        int tags = n - 2;
        uint32_t off = sw_is_string(p, leaf)
            ? sw_string_alloc_site(p, p->string_limit, "string parameter", line)
            : sw_array_alloc_site(p, SW_MAX_ARRAY, "array parameter", line);
        uint16_t src = sw_read_slot(v->slots[tags]);
        uint16_t safe = sw_optional_safe_count_slots(p, type, v, line);
        uint16_t dst = sw_glob_addr(off);
        if (sw_is_string(p, leaf)) dst = sw_string_buffer(p, dst, safe, line);
        sw_array_copy_dynamic(p, dst, src, safe, line);
        sw_write_slot(v->slots[tags], dst);
        sw_write_slot(v->slots[tags + 1], safe);
    }
}



void sw_store_optional_aggregate(SwiftParser *p, SwVar *v, SwVal value,
                                        int line) {
    value = sw_convert(p, value, v->type, line);
    int n = sw_type_nvals(p, v->type);
    int tags = n - 2;
    if (value.n != n)
        sw_die(line, "optional aggregate has the wrong shape");
    uint16_t count = sw_optional_safe_count_wires(p, v->type, value, line);
    uint16_t dst = sw_read_slot(v->slots[tags]);
    if (sw_is_string(p, sw_optional_aggregate_leaf(p, v->type))) {
        dst = sw_string_buffer(p, dst, count, line);
        sw_write_slot(v->slots[tags], dst);
    }
    sw_array_copy_dynamic(p, dst, value.w[n - 2], count, line);
    for (int i = 0; i < tags; i++)
        sw_write_slot(v->slots[i], value.w[i]);
    sw_write_slot(v->slots[n - 1], count);
}



int sw_is_param(SwiftParser *p, int type) {
    return type >= 0 && p->types[type].kind == SW_T_PARAM;
}



SwVal sw_optional_none(SwiftParser *p, int want, int line) {
    int inner_n = sw_type_nvals(p, want) - 1;
    SwVal r;
    memset(&r, 0, sizeof(r));
    r.type = want;
    r.n = 1 + inner_n;
    r.w[0] = sw_const(0);
    for (int i = 0; i < inner_n; i++) r.w[1 + i] = sw_const(0);
    (void)line;
    return r;
}



SwVal sw_dot_none_value(SwiftParser *p, int want, int line) {
    SwType *wt = &p->types[want];
    if (wt->kind != SW_T_ENUM)
        sw_die(line, "'.none' requires an optional or enum type");
    SwEnum *en = &p->enums[wt->ref];
    for (int ci = 0; ci < en->ncases; ci++) {
        SwEnumCase *ec = &en->cases[ci];
        if (strcmp(ec->name, "none") != 0) continue;
        if (ec->nfields != 0)
            sw_die(line, "enum case '.none' has an associated value");
        SwVal r;
        memset(&r, 0, sizeof(r));
        r.type = want;
        if (!en->has_payload) {
            r.n = 1;
            r.w[0] = sw_const(ec->value);
        } else {
            r.n = 1 + en->payload_nvals;
            r.w[0] = sw_const(ec->value);
            for (int i = 0; i < en->payload_nvals; i++) r.w[1 + i] = sw_const(0);
        }
        return r;
    }
    sw_die(line, "'.none' requires an optional type or an enum with a payload-free 'none' case");
    return (SwVal){0};
}



SwVal sw_convert_some(SwiftParser *p, SwVal v, int want, int line) {
    SwType *wt = &p->types[want];
    if (wt->kind != SW_T_OPTIONAL)
        sw_die(line, "'.some(...)' requires an optional type");
    int inner = wt->inner;
    int inner_n = sw_type_nvals(p, want) - 1;
    SwVal payload;
    if (v.some_depth <= 1) {
        SwVal base;
        memset(&base, 0, sizeof(base));
        base.type = v.some_base;
        base.n = 1;
        base.w[0] = sw_const(0);
        payload = sw_convert(p, base, inner, line);
    } else {
        SwVal deeper = v;
        deeper.some_depth--;
        payload = sw_convert(p, deeper, inner, line);
    }
    if (payload.n != inner_n)
        sw_die(line, "optional payload has the wrong shape");
    SwVal r;
    memset(&r, 0, sizeof(r));
    r.type = want;
    r.n = 1 + inner_n;
    r.w[0] = sw_const(1);
    for (int i = 0; i < inner_n; i++) r.w[1 + i] = payload.w[i];
    return r;
}



/* Keep JSON scalars and immutable collection views inline. The type
 * index distinguishes Bool from Int and NSNull from a missing optional. */
int sw_any_payload(SwiftParser *p, int type) {
    if (type < 0) return 0;
    SwType t = p->types[type];
    switch (t.kind) {
    case SW_T_INT: case SW_T_BOOL: case SW_T_DOUBLE: case SW_T_STRING:
    case SW_T_NS_MENU_ITEM: return 1;
    case SW_T_OBJC_BOOL: case SW_T_NSNULL: return 1;
    case SW_T_DATA: case SW_T_DATE: case SW_T_UUID: case SW_T_URL:
    case SW_T_INT32: case SW_T_UINT16: case SW_T_UINT32: case SW_T_INT64: case SW_T_UINT64: case SW_T_UINT8: case SW_T_FLOAT:
        return 1;
    case SW_T_STRUCT: case SW_T_ENUM: return !sw_managed_type(p, type);
    case SW_T_VALUE_ARRAY: return p->types[t.inner].kind == SW_T_ANY;
    case SW_T_DICT: return t.ref == SW_TYPE_STRING && p->types[t.inner].kind == SW_T_ANY;
    default: return 0;
    }
}

static SwVal sw_narrow_integer(SwiftParser *p, SwVal v, SwTKind kind, int exact, int line) {
    int type = sw_type_intern(p, kind, 0, 0);
    int bits = kind == SW_T_UINT8 || kind == SW_T_C_CHAR ? 8 : kind == SW_T_UINT16 ? 16 : 32;
    if (!exact && v.type == type) return v;
    int signed_kind = kind == SW_T_INT32 || kind == SW_T_C_CHAR;
    if (v.type != SW_TYPE_INT && !sw_fixed_integer(p, v.type))
        sw_die(line, "%sInt%d requires an integer", signed_kind ? "" : "U", bits);
    long long n;
    if (!exact && signed_kind && v.integer_literal && sw_const_eval(v.w[0], &n, 0)) {
        long long limit = 1LL << (bits - 1);
        if (n < -limit || n >= limit || (p->types[v.type].kind == SW_T_UINT64 && n < 0))
            sw_die(line, "Int%d literal out of range", bits);
        return (SwVal){.type = type, .n = 1, .w = {v.w[0]}};
    }
    if (!exact && kind == SW_T_UINT8 && v.integer_literal && sw_const_eval(v.w[0], &n, 0)) {
        if (n < 0 || n > 255) sw_die(line, "UInt8 literal must be in 0...255");
        return (SwVal){.type = type, .n = 1, .w = {v.w[0]}};
    }
    if (!exact && kind == SW_T_UINT16 && v.integer_literal && sw_const_eval(v.w[0], &n, 0)) {
        if (n < 0 || n > UINT16_MAX) sw_die(line, "UInt16 literal out of range");
        return (SwVal){.type = type, .n = 1, .w = {v.w[0]}};
    }
    uint16_t checked = v.w[0];
    if (signed_kind) {
        if (p->types[v.type].kind == SW_T_UINT64) bits--;
        else checked = sw_node(OP_ADD, FLAG_PURE, 0, checked, sw_const(1LL << (bits - 1)), WIRE_NONE, 0);
    }
    uint16_t fits = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, checked,
                            sw_const(1LL << bits), WIRE_NONE, 0);
    if (exact) {
        uint16_t payload = sw_node(OP_MUX, FLAG_PURE, 0, v.w[0], sw_const(0), fits, 0);
        return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, type), .n = 2, .w = {fits, payload}};
    }
    uint32_t ok = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, fits, WIRE_NONE, WIRE_NONE, ok);
    sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ok);
    return (SwVal){.type = type, .n = 1, .w = {v.w[0]}};
}

SwVal sw_checked_integer(SwiftParser *p, SwVal v, SwTKind kind, int line) {
    return sw_narrow_integer(p, v, kind, 0, line);
}

SwVal sw_exact_integer(SwiftParser *p, SwVal v, SwTKind kind, int line) {
    return sw_narrow_integer(p, v, kind, 1, line);
}

/* Collection upcasts change the value stride. Dictionary keys stay
 * in place relative to the beginning of each new entry. */
SwVal sw_convert_collection(SwiftParser *p, SwVal input, int want, unsigned *valid, int line) {
    SwType src_type = p->types[input.type];
    int keys = src_type.kind == SW_T_DICT ? sw_type_nvals(p, src_type.ref) : 0;
    int elem = src_type.kind == SW_T_ARRAY ? SW_TYPE_INT : src_type.inner;
    int width = keys + (p->types[want].kind == SW_T_ARRAY ? 1 : sw_type_nvals(p, p->types[want].inner));
    SwVal item = {.type = elem, .n = sw_type_nvals(p, elem)};
    uint16_t words = sw_node(OP_MUL, FLAG_PURE, 0, input.w[1], sw_const(width), WIRE_NONE, 0);
    uint16_t size = sw_node(OP_MUX, FLAG_PURE, 0, words, sw_const(1), words, 0);
    SwVal out = {.type = want, .n = 2, .w = {sw_field_arena_alloc_words(p, size, line), input.w[1]}};
    unsigned index = sw_new_slot(p->core);
    sw_write_slot(index, sw_const(0));
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t i = sw_read_slot(index);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, i, input.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
    uint16_t src = sw_sequence_address(p, input, i, keys + item.n, line);
    for (int j = 0; j < item.n; j++)
        item.w[j] = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), src, WIRE_NONE, WIRE_NONE, (keys + j) * 8);
    int target = p->types[want].kind == SW_T_ARRAY ? SW_TYPE_INT : p->types[want].inner;
    SwVal box;
    if (valid) {
        box = sw_any_project(p, item, target, 0, 0, line);
        sw_write_slot(*valid, box.w[0]);
        sw_node(OP_BRZ, 0, 0, box.w[0], WIRE_NONE, WIRE_NONE, done);
        box.type = target;
        memmove(box.w, box.w + 1, (--box.n) * sizeof(box.w[0]));
    } else box = sw_convert(p, item, target, line);
    uint16_t dst = sw_sequence_address(p, out, i, width, line);
    if (keys) sw_array_copy_dynamic(p, dst, src, sw_const(keys), line);
    for (int j = 0; j < box.n; j++)
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), dst, WIRE_NONE, box.w[j], (keys + j) * 8);
    sw_write_slot(index, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return out;
}

int64_t sw_integer_bound(SwiftParser *p, int type, int maximum) {
    switch (p->types[type].kind) {
    case SW_T_INT: case SW_T_INT64: return maximum ? INT64_MAX : INT64_MIN;
    case SW_T_INT32: return maximum ? INT32_MAX : INT32_MIN;
    case SW_T_C_CHAR: return maximum ? INT8_MAX : INT8_MIN;
    case SW_T_UINT8: return maximum ? UINT8_MAX : 0;
    case SW_T_UINT16: return maximum ? UINT16_MAX : 0;
    case SW_T_UINT32: return maximum ? UINT32_MAX : 0;
    case SW_T_UINT64: return maximum ? -1 : 0;
    default: sw_die(p->lex.line, "expected integer type");
    }
    return 0;
}

int sw_geometry_type(SwiftParser *p, int type) {
    if (!p->imports_graphics || !sw_is_struct(p, type)) return 0;
    const char *name = p->structs[p->types[type].ref].name;
    return !strcmp(name, "CGPoint") || !strcmp(name, "CGSize") || !strcmp(name, "CGRect");
}

int sw_fixed_integer(SwiftParser *p, int type) {
    if (type < 0) return 0;
    SwTKind kind = p->types[type].kind;
    return kind == SW_T_C_CHAR || kind == SW_T_INT32 || kind == SW_T_INT64 || kind == SW_T_UINT8 ||
           kind == SW_T_UINT16 || kind == SW_T_UINT32 || kind == SW_T_UINT64;
}

int sw_is_error(SwiftParser *p, int type) {
    return sw_is_protocol(p, type) && !strcmp(p->protocols[p->types[type].ref].name, "Error");
}

SwVal sw_convert(SwiftParser *p, SwVal v, int want, int line) {
    if (v.type == SW_TYPE_VOID)
        sw_die(line, "a Void array method result cannot be used as a value");
    if (want < 0) return v;
    if (v.is_borrow)
        sw_die(line, "'&' is only supported for 'inout [Int]' parameters of "
               "free functions in the S6d subset");
    SwType *wt = &p->types[want];
    if (wt->kind == SW_T_URL_RESPONSE && v.type >= 0 && p->types[v.type].kind == SW_T_HTTP_RESPONSE)
        return (SwVal){.type = want, .n = 1, .w = {v.w[0]}};
    if (wt->kind == SW_T_OBJC_BOOL && v.type == SW_TYPE_BOOL)
        return (SwVal){.type = want, .n = 1, .w = {v.w[0]}};
    if (v.type == SW_TYPE_EMPTY_ARRAY) {
        if (sw_is_option_set(p, want)) return sw_option_value(p, want, sw_const(0), line);
        if (wt->kind == SW_T_OPTIONAL)
            return sw_convert(p, sw_convert(p, v, wt->inner, line), want, line);
        if (wt->kind != SW_T_ARRAY && wt->kind != SW_T_VALUE_ARRAY && wt->kind != SW_T_SET)
            sw_die(line, "empty array needs an array type");
        v.type = want;
        if (wt->kind == SW_T_ARRAY)
            v.w[0] = sw_glob_addr(sw_array_alloc_site(p, 1, "empty array", line));
        return v;
    }
    if (v.type == SW_TYPE_EMPTY_DICT) {
        if (wt->kind == SW_T_OPTIONAL)
            return sw_convert(p, sw_convert(p, v, wt->inner, line), want, line);
        if (wt->kind != SW_T_DICT) sw_die(line, "empty dictionary needs a dictionary type");
        v.type = want;
        return v;
    }
    if (v.type == SW_TYPE_NIL) {
        if (wt->kind == SW_T_OPTIONAL)
            return sw_optional_none(p, want, line);
        sw_die(line, "'nil' requires an optional type");
    }
    if (v.type == SW_TYPE_DOT_NONE) {
        if (wt->kind == SW_T_OPTIONAL)
            return sw_optional_none(p, want, line);
        return sw_dot_none_value(p, want, line);
    }
    if (v.type == SW_TYPE_SOME)
        return sw_convert_some(p, v, want, line);
    if (v.type == SW_TYPE_INVALID)
        sw_die(line, "invalid initializer");
    if (v.type == want) return v;
    if (v.type >= 0 && p->types[v.type].kind == SW_T_REVERSED_ARRAY &&
        (wt->kind == SW_T_VALUE_ARRAY || wt->kind == SW_T_ARRAY))
        return sw_convert(p, sw_collect_view(p, v, line), want, line);
    if (v.type >= 0) {
        SwType src = p->types[v.type];
        if (wt->kind == SW_T_NS_OBJECT_PROTOCOL) {
            if (src.kind == SW_T_CLASS && p->classes[src.ref].view_dealloc) {
                uint16_t native = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), v.w[0], WIRE_NONE, WIRE_NONE, 0);
                return (SwVal){.type = want, .n = 1, .w = {native}};
            }
            if (sw_objc_kind(src.kind) && v.n == 1)
                return (SwVal){.type = want, .n = 1, .w = {v.w[0]}};
        }
        if (wt->kind == SW_T_CLASS && src.kind == SW_T_CLASS) {
            if (p->classes[src.ref].swift_parent == want) { v.type = want; return v; }
            for (int base = p->classes[src.ref].view_parent; base; base = p->classes[p->types[base].ref].view_parent) {
                if (base == want) { v.type = want; return v; }
            }
        }
        if (wt->kind == SW_T_NS_RESPONDER) {
            if (src.kind == SW_T_NS_VIEW || src.kind == SW_T_NS_WINDOW) { v.type = want; return v; }
            if (src.kind == SW_T_CLASS && p->classes[src.ref].view_dealloc) {
                uint16_t native = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), v.w[0], WIRE_NONE, WIRE_NONE, 0);
                return (SwVal){.type = want, .n = 1, .w = {native}};
            }
        }
        if (wt->kind == SW_T_NS_WINDOW && src.kind == SW_T_CLASS && p->classes[src.ref].appkit_controller == SW_NATIVE_WINDOW) {
            uint16_t native = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), v.w[0], WIRE_NONE, WIRE_NONE, 0);
            return (SwVal){.type = want, .n = 1, .w = {native}};
        }
        if (wt->kind == SW_T_NS_VIEW && src.kind == SW_T_CLASS && p->classes[src.ref].view_dealloc &&
            !p->classes[src.ref].appkit_controller && (!wt->ref || want == p->classes[src.ref].view_base)) {
            uint16_t native = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), v.w[0], WIRE_NONE, WIRE_NONE, 0);
            return (SwVal){.type = want, .n = 1, .w = {native}};
        }
        if ((wt->kind == SW_T_NS_VIEW || wt->kind == SW_T_NS_CODER || wt->kind == SW_T_CA_LAYER) && !wt->ref && src.kind == wt->kind) {
            v.type = want;
            return v;
        }
        int dict = src.kind == SW_T_DICT && src.ref == SW_TYPE_STRING;
        int array = src.kind == SW_T_VALUE_ARRAY || src.kind == SW_T_ARRAY;
        if (wt->kind == SW_T_ANY && (dict || array) && !sw_any_payload(p, v.type)) {
            int target = dict ? sw_dict_type(p, SW_TYPE_STRING, want, line) : sw_array_type(p, want, line);
            v = sw_convert_collection(p, v, target, NULL, line);
        } else if ((array && wt->kind == SW_T_VALUE_ARRAY) || (dict && wt->kind == SW_T_DICT && wt->ref == src.ref)) {
            if (src.kind == SW_T_VALUE_ARRAY && sw_is_optional(p, wt->inner) &&
                p->types[wt->inner].inner == src.inner && !sw_managed_type(p, want))
                return sw_convert_collection(p, v, want, NULL, line);
            if (p->types[wt->inner].kind == SW_T_ANY || (array && sw_is_protocol(p, wt->inner) && !sw_managed_type(p, want)))
                return sw_convert_collection(p, v, want, NULL, line);
        }
    }
    if ((wt->kind == SW_T_ANY || (wt->kind == SW_T_PROTOCOL && !p->protocols[wt->ref].class_only)) &&
        sw_managed_type(p, v.type))
        sw_die(line, "boxing values with managed references is unsupported");
    if (wt->kind == SW_T_URL_TASK && v.type >= 0 && p->types[v.type].kind == SW_T_URL_DATA_TASK)
        return (SwVal){.type = want, .n = 1, .w = {v.w[0]}};
    if (wt->kind == SW_T_MAIN_CALLBACK && v.type >= 0 && p->types[v.type].kind == SW_T_CALLBACK &&
        p->types[v.type].ref == wt->ref && p->types[v.type].inner == wt->inner) {
        v.type = want;
        return v;
    }
    if (wt->kind == SW_T_SUBSTRING && v.type == SW_TYPE_STRING && v.string_literal) {
        v.type = want;
        return v;
    }
    if ((wt->kind == SW_T_CHARACTER || wt->kind == SW_T_SCALAR) && v.type == SW_TYPE_STRING) {
        if (!v.scalar_literal) sw_die(line, "%s requires a single Unicode scalar literal",
                                     wt->kind == SW_T_SCALAR ? "Unicode.Scalar" : "Character");
        v.type = want;
        v.string_literal = v.scalar_literal = 0;
        return v;
    }
    /* Tuple labels do not change element storage. Apply the same label
     * checks to arrays without rebuilding their backing buffer. */
    int from_type = v.type, to_type = want;
    if (wt->kind == SW_T_VALUE_ARRAY && v.type >= 0 && p->types[v.type].kind == SW_T_VALUE_ARRAY) {
        from_type = p->types[v.type].inner;
        to_type = wt->inner;
    }
    if (sw_is_struct(p, to_type) && sw_is_struct(p, from_type)) {
        SwStruct *from = &p->structs[p->types[from_type].ref], *to = &p->structs[p->types[to_type].ref];
        if (from->is_tuple && to->is_tuple && from->nfields == to->nfields) {
            for (int i = 0; i < to->nfields; i++) {
                const char *a = from->fields[i].name, *b = to->fields[i].name;
                if (from->fields[i].type != to->fields[i].type ||
                    (sw_is_id_start(a[0]) && sw_is_id_start(b[0]) && strcmp(a, b)))
                    sw_die(line, "tuple element type or label mismatch");
            }
            v.type = want;
            return v;
        }
    }
    if (wt->kind == SW_T_ANY) {
        if (!sw_any_payload(p, v.type) || v.n != sw_type_nvals(p, v.type))
            sw_die(line, "unsupported conversion to Any");
        v = sw_copy_aggregate_field(p, v, v.type, line);
        if (v.n > 2) {
            uint16_t box = sw_field_arena_alloc_words(p, sw_const(v.n), line);
            for (int j = 0; j < v.n; j++)
                sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), box, WIRE_NONE, v.w[j], j * 8);
            return (SwVal){.type = want, .n = 3, .w = {sw_const(v.type), box, sw_const(0)}};
        }
        return (SwVal){.type = want, .n = 3,
                       .w = {sw_const(v.type), v.n ? v.w[0] : sw_const(0), v.n == 2 ? v.w[1] : sw_const(0)}};
    }
    if (wt->kind == SW_T_STRUCT && v.type == SW_TYPE_INT && v.integer_literal) {
        SwInitializer *init = p->structs[wt->ref].integer_literal_init;
        if (init) return sw_call_flat(p, init->core, v.w, v.n, want, NULL, 0, line);
    }
    if (wt->kind == SW_T_STRUCT && v.type == SW_TYPE_STRING && v.string_literal) {
        SwInitializer *init = p->structs[wt->ref].string_literal_init;
        if (init) return sw_call_flat(p, init->core, v.w, v.n, want, NULL, 0, line);
    }
    if (wt->kind == SW_T_SET && v.array_literal) return sw_make_set(p, want, v, line);
    if (want == SW_TYPE_FLOAT && (v.integer_literal || v.float_literal))
        return sw_float_convert(p, v, want, line);
    if (want == SW_TYPE_DOUBLE && v.type == SW_TYPE_INT && v.integer_literal) {
        uint16_t fp = sw_node(OP_ITOF, FLAG_PURE | FLAG_FLOAT, 0, v.w[0], WIRE_NONE, WIRE_NONE, 0);
        return (SwVal){.type = want, .n = 1, .w = {sw_double_bits(p, fp, 0)}};
    }
    if (wt->kind == SW_T_INT64 && v.type == SW_TYPE_INT && v.integer_literal) {
        v.type = want;
        return v;
    }
    if ((wt->kind == SW_T_INT32 || wt->kind == SW_T_C_CHAR) && v.type == SW_TYPE_INT && v.integer_literal)
        return sw_checked_integer(p, v, wt->kind, line);
    if ((wt->kind == SW_T_UINT16 || wt->kind == SW_T_UINT32 || wt->kind == SW_T_UINT8) && v.type == SW_TYPE_INT && v.integer_literal > 0)
        return sw_checked_integer(p, v, wt->kind, line);
    if (wt->kind == SW_T_UINT64 && v.type == SW_TYPE_INT && (v.integer_literal > 0 || v.shifted_literal)) {
        v.type = want;
        return v;
    }
    if (wt->kind == SW_T_STRING) {
        if (!sw_is_string(p, v.type))
            sw_die(line, "type mismatch: expected a String");
        return v;
    }
    if (wt->kind == SW_T_ARRAY) {
        if (!sw_is_array(p, v.type))
            sw_die(line, "type mismatch: expected an array");
        SwType *vt = &p->types[v.type];
        if (vt->ref != wt->ref)
            sw_die(line, "array element type mismatch");
        if (wt->inner != 0 && vt->inner != 0 && vt->inner != wt->inner)
            sw_die(line, "array capacity mismatch in the S6a subset");
        /* A bare [Int] annotation adopts the initializer's concrete capacity. */
        return v;
    }
    if (sw_is_error(p, want)) {
        uint16_t status = sw_error_status(p, v, line);
        return (SwVal){.type = want, .n = 2, .w = {sw_const(0), status}};
    }
    if (wt->kind == SW_T_PROTOCOL) {
        SwiftParser *pp = p;
        int proto_ref = wt->ref;
        /* Protocol boxes carry the concrete type tag and payload address.
         * Upcasting preserves both and changes only the visible interface. */
        if (sw_is_protocol(p, v.type) &&
            p->protocols[p->types[v.type].ref].inherits[proto_ref]) {
            v.type = want;
            return v;
        }
        SwType *st = &pp->types[v.type];
        bool ok = false;
        const char *kind = "value";
        char tname[48] = "";
        int *protos = NULL;
        int nproto = 0;
        if (st->kind == SW_T_CLASS) {
            SwClass *cd = &pp->classes[st->ref];
            kind = "class";
            snprintf(tname, sizeof(tname), "%s", cd->name);
            protos = cd->protos;
            nproto = cd->nproto;
        } else if (st->kind == SW_T_STRUCT) {
            SwStruct *sd = &pp->structs[st->ref];
            kind = "struct";
            snprintf(tname, sizeof(tname), "%s", sd->name);
            protos = sd->protos;
            nproto = sd->nproto;
        } else if (st->kind == SW_T_ENUM) {
            SwEnum *en = &pp->enums[st->ref];
            kind = "enum";
            snprintf(tname, sizeof(tname), "%s", en->name);
            protos = en->protos;
            nproto = en->nproto;
        } else if (!strcmp(pp->protocols[proto_ref].name, "Sendable") && sw_type_conforms(p, v.type, proto_ref)) {
            ok = true;
            sw_type_display(p, v.type, tname, sizeof(tname));
            v = sw_copy_aggregate_field(p, v, v.type, line);
        } else {
            sw_die(line, "protocol '%s' requires a conforming class, struct or enum value",
                   pp->protocols[proto_ref].name);
        }
        for (int i = 0; i < nproto; i++)
            if (protos[i] == proto_ref) { ok = true; break; }
        if (!ok)
            sw_die(line, "%s '%s' does not conform to protocol '%s'",
                   kind, tname, pp->protocols[proto_ref].name);
        SwVal r;
        memset(&r, 0, sizeof(r));
        r.type = want;
        r.n = 2;
        r.w[0] = sw_const(sw_type_tag(pp, v.type));
        if (st->kind == SW_T_CLASS) {
            if (v.n != 1) sw_die(line, "malformed class value");
            r.w[1] = v.w[0];
        } else {
            int n = sw_type_nvals(pp, v.type);
            if (v.n != n) sw_die(line, "malformed %s value", kind);
            /* The dispatcher and the caller can box values concurrently.
             * Every payload word below is initialized before publication. */
            uint16_t box = p->in_actor_method
                ? sw_field_arena_alloc_words(p, sw_const(n ? n : 1), line)
                : sw_alloc_words(pp, n, tname, line);
            uint8_t aux = sw_mem_aux_i64();
            for (int j = 0; j < n; j++)
                sw_node(OP_MEM_ST, 0, aux, box, WIRE_NONE, v.w[j], j * 8);
            r.w[1] = box;
        }
        return r;
    }
    if (wt->kind == SW_T_OPTIONAL) {
        int inner_n = sw_type_nvals(p, want) - 1;
        if (sw_is_optional(p, v.type)) {
            if (p->types[v.type].inner == wt->inner) { v.type = want; return v; }
            if (v.type == wt->inner) {
                if (v.n != inner_n)
                    sw_die(line, "optional payload has the wrong shape");
                SwVal r;
                memset(&r, 0, sizeof(r));
                r.type = want;
                r.n = 1 + inner_n;
                r.w[0] = sw_const(1);
                for (int i = 0; i < inner_n; i++) r.w[1 + i] = v.w[i];
                return r;
            }
            int vin = p->types[v.type].inner;
            int vin_n = sw_type_nvals(p, vin);
            if (v.n == 1 + vin_n) {
                SwVal iv;
                memset(&iv, 0, sizeof(iv));
                iv.type = vin;
                iv.n = vin_n;
                for (int i = 0; i < vin_n; i++) iv.w[i] = v.w[1 + i];
                /* AUDIT[ORANGE] SWIFT-18 (source): T? -> U? eagerly evaluates inner convert on nil (leaks arena) */
                SwVal cv = sw_convert(p, iv, wt->inner, line);
                if (cv.n != inner_n)
                    sw_die(line, "optional payload has the wrong shape");
                SwVal r;
                memset(&r, 0, sizeof(r));
                r.type = want;
                r.n = 1 + inner_n;
                r.w[0] = v.w[0];
                for (int i = 0; i < inner_n; i++)
                    r.w[1 + i] = sw_node(OP_MUX, FLAG_PURE, 0, cv.w[i],
                                         sw_const(0), v.w[0], 0);
                return r;
            }
        } else {
            SwVal inner = sw_convert(p, v, wt->inner, line);
            if (inner.n != inner_n)
                sw_die(line, "optional payload has the wrong shape");
            SwVal r;
            memset(&r, 0, sizeof(r));
            r.type = want;
            r.n = 1 + inner_n;
            r.w[0] = sw_const(1);
            for (int i = 0; i < inner_n; i++) r.w[1 + i] = inner.w[i];
            return r;
        }
    }
    if ((wt->kind == SW_T_STRUCT && sw_is_struct(p, v.type) &&
         wt->ref == p->types[v.type].ref) ||
        (wt->kind == SW_T_CLASS && sw_is_class(p, v.type) &&
         wt->ref == p->types[v.type].ref)) {
        v.type = want;
        return v;
    }
    char from[96], to[96];
    sw_type_display(p, v.type, from, sizeof(from));
    sw_type_display(p, want, to, sizeof(to));
    sw_die(line, "type mismatch: cannot convert %s to %s", from, to);
    return v;
}



/* --- parser helpers ------------------------------------------------------ */

void sw_expect_sym(SwiftParser *p, const char *text) {
    if (p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, text) != 0)
        sw_die(p->lex.t.line, "expected '%s', found '%s'", text,
               p->lex.t.text[0] ? p->lex.t.text : "end of file");
    sw_next(&p->lex);
}



int sw_accept_sym(SwiftParser *p, const char *text) {
    if (p->lex.t.kind == SW_SYM && strcmp(p->lex.t.text, text) == 0) {
        sw_next(&p->lex);
        return 1;
    }
    return 0;
}



int sw_struct_field_index(const SwStruct *sd, const char *name) {
    for (int i = 0; i < sd->nfields; i++) {
        if (!strcmp(sd->fields[i].name, name)) return i;
        if (sd->is_tuple && name[0] >= '0' && name[0] <= '9') {
            char position[16];
            snprintf(position, sizeof(position), "%d", i);
            if (!strcmp(position, name)) return i;
        }
    }
    return -1;
}

void sw_tuple_label(SwiftParser *p, char labels[][48], int index) {
    snprintf(labels[index], 48, "%d", index);
    if (p->lex.t.kind != SW_ID) return;
    SwLexer look = p->lex;
    sw_next(&look);
    if (look.t.kind != SW_SYM || strcmp(look.t.text, ":")) return;
    if (strlen(p->lex.t.text) >= 48) sw_die(p->lex.t.line, "tuple label too long");
    for (int i = 0; i < index; i++)
        if (!strcmp(labels[i], p->lex.t.text)) sw_die(p->lex.t.line, "duplicate tuple label");
    strcpy(labels[index], p->lex.t.text);
    p->lex = look;
    sw_next(&p->lex);
}

/* Swift ABI sizes, independent of the number of internal value wires.
 * Only accept types whose size and stride are identical. */
int sw_memory_layout(SwiftParser *p, int line) {
    sw_expect_sym(p, "<");
    int type = sw_parse_type(p);
    sw_expect_sym(p, ">");
    sw_expect_sym(p, ".");
    if (p->lex.t.kind != SW_ID || (strcmp(p->lex.t.text, "size") && strcmp(p->lex.t.text, "stride")))
        sw_die(line, "expected MemoryLayout size or stride");
    sw_next(&p->lex);
    switch (p->types[type].kind) {
    case SW_T_BOOL: case SW_T_C_CHAR: case SW_T_UINT8: return 1;
    case SW_T_UINT16: return 2;
    case SW_T_INT32: case SW_T_UINT32: case SW_T_FLOAT: return 4;
    case SW_T_INT64: case SW_T_UINT64: case SW_T_DOUBLE: return 8;
    case SW_T_INT: case SW_T_RAW_POINTER: return cf_target_ilp32() ? 4 : 8;
    case SW_T_OPTIONAL:
        if (p->types[p->types[type].inner].kind == SW_T_RAW_POINTER) return cf_target_ilp32() ? 4 : 8;
        break;
    case SW_T_STRUCT: {
        const char *name = p->structs[p->types[type].ref].name;
        if (!strcmp(name, "SIMD2<Float>")) return 8;
        if (!strcmp(name, "SIMD4<Float>") || !strcmp(name, "SIMD16<UInt8>")) return 16;
        break;
    }
    default: break;
    }
    sw_die(line, "unsupported Swift MemoryLayout type");
    return 0;
}

int sw_simd_width(SwiftParser *p, const char *name) {
    int width = !strcmp(name, "SIMD2") ? 2 : !strcmp(name, "SIMD4") ? 4 : !strcmp(name, "SIMD16") ? 16 : 0;
    return width && !sw_gen_type_find(p, name) && sw_named_type(p, name) < 0 ? width : 0;
}

/* Model lane access as ordinary Swift value fields. This is the compiler's
 * internal flattened representation, independent of Metal buffer packing. */
int sw_simd_type(SwiftParser *p, int width, int line) {
    sw_expect_sym(p, "<");
    int scalar = sw_parse_type(p);
    if (width == 16) {
        if (p->types[scalar].kind != SW_T_UINT8) sw_die(line, "expected UInt8 SIMD16 lanes");
    } else if (scalar != SW_TYPE_FLOAT) sw_die(line, "expected Float SIMD lanes");
    sw_expect_sym(p, ">");
    const char *name = width == 16 ? "SIMD16<UInt8>" : width == 2 ? "SIMD2<Float>" : "SIMD4<Float>";
    SwStruct *sd = sw_struct_find(p, name);
    if (sd) return sd->type_id;
    if (p->struct_count == SW_MAX_STRUCTS) sw_die(line, "too many structs");
    int idx = p->struct_count++;
    sd = &p->structs[idx];
    memset(sd, 0, sizeof(*sd));
    cf_str_copy(sd->name, sizeof(sd->name), name);
    sd->type_id = sw_type_intern(p, SW_T_STRUCT, idx, 0);
    sd->equatable = 1;
    if (width == 16) {
        /* Pack eight byte lanes per word, with lane zero in the low byte. */
        sd->nfields = sd->total_nvals = 2;
        for (int i = 0; i < 2; i++) {
            sd->fields[i].type = sw_type_intern(p, SW_T_UINT64, 0, 0);
            sd->field_off[i] = i;
        }
        if (p->nstatic_lets >= SW_MAX_STATIC_LETS) sw_die(line, "too many static constants");
        SwStaticLet *count = &p->static_lets[p->nstatic_lets++];
        count->owner = sd->type_id;
        count->type = SW_TYPE_INT;
        strcpy(count->name, "scalarCount");
        count->literal = (SwToken){.kind = SW_INT, .value = 16, .line = line};
        return sd->type_id;
    }
    sd->nfields = sd->total_nvals = width;
    for (int i = 0; i < width; i++) {
        sd->fields[i].name[0] = "xyzw"[i];
        sd->fields[i].type = SW_TYPE_FLOAT;
        sd->field_off[i] = i;
    }
    return sd->type_id;
}

static int sw_tuple_layout(SwiftParser *p, const int *types, char labels[][48], int n, int line) {
    for (int i = 0; i < p->struct_count; i++) {
        SwStruct *sd = &p->structs[i];
        if (!sd->is_tuple || sd->nfields != n) continue;
        int same = 1;
        for (int j = 0; j < n; j++)
            if (sd->fields[j].type != types[j] || strcmp(sd->fields[j].name, labels[j])) { same = 0; break; }
        if (same) return sd->type_id;
    }
    if (p->struct_count == SW_MAX_STRUCTS)
        sw_die(line, "too many structs/tuples");
    int idx = p->struct_count++;
    SwStruct *sd = &p->structs[idx];
    memset(sd, 0, sizeof(*sd));
    sd->is_tuple = 1;
    snprintf(sd->name, sizeof(sd->name), "__tuple_%d", idx);
    sd->type_id = sw_type_intern(p, SW_T_STRUCT, idx, 0);
    int off = 0;
    for (int i = 0; i < n; i++) {
        snprintf(sd->fields[i].name, sizeof(sd->fields[i].name), "%s", labels[i]);
        sd->fields[i].type = types[i];
        sd->field_off[i] = off;
        off += sw_type_nvals(p, types[i]);
        if (off > SW_MAX_WIRES)
            sw_die(line, "tuple exceeds the flattened wire limit");
    }
    sd->nfields = n;
    sd->total_nvals = off;
    return sd->type_id;
}



int sw_tuple_type(SwiftParser *p, const int *types, char labels[][48], int n, int line) {
    if (n < 1 || n > SW_MAX_STRUCT_FIELDS)
        sw_die(line, "tuple arity out of range");
    return sw_tuple_layout(p, types, labels, n, line);
}

/* Set entries are already immutable, including their String storage. */
int sw_set_insert_type(SwiftParser *p, int elem, int line) {
    int types[] = {SW_TYPE_BOOL, elem};
    char labels[][48] = {"inserted", "memberAfterInsert"};
    return sw_tuple_layout(p, types, labels, 2, line);
}

int sw_set_type(SwiftParser *p, int elem, int line) {
    if (elem < 0 || (elem != SW_TYPE_INT && !sw_is_param(p, elem) && !sw_fixed_integer(p, elem) && elem != SW_TYPE_STRING && p->types[elem].kind != SW_T_CHARACTER &&
                     p->types[elem].kind != SW_T_SCALAR && p->types[elem].kind != SW_T_SUBSTRING && p->types[elem].kind != SW_T_STRING_INDEX &&
                     p->types[elem].kind != SW_T_UUID &&
                     p->types[elem].kind != SW_T_URL &&
                     !(sw_is_enum(p, elem) && sw_hashable_field(p, elem)) &&
                     !(sw_is_struct(p, elem) && p->structs[p->types[elem].ref].hashable)))
        sw_die(line, "Set requires Int, String, Substring, Character, String.Index, UUID, URL, a Hashable enum or a Hashable struct");
    return sw_type_intern(p, SW_T_SET, elem, elem);
}

/* Mutable Int arrays use the original capacity-aware storage. Other
 * elements use an immutable arena snapshot with a fixed word stride. */
int sw_array_type(SwiftParser *p, int elem, int line) {
    if (elem == SW_TYPE_INT) return sw_type_intern(p, SW_T_ARRAY, elem, 0);
    if (elem >= 0) {
        switch (p->types[elem].kind) {
        case SW_T_SCALAR: return sw_type_intern(p, SW_T_SCALAR_ARRAY, 0, 0);
        case SW_T_WORK_ITEM: case SW_T_NS_CONTEXT: case SW_T_CG_CONTEXT: case SW_T_NS_IMAGE: case SW_T_NS_PATH: case SW_T_PASTEBOARD_TYPE: case SW_T_CA_LAYER: case SW_T_CLASS: case SW_T_MTL_BUFFER: case SW_T_UT_TYPE: case SW_T_NS_COLOR: case SW_T_NS_FONT:
        case SW_T_RANGE: case SW_T_OPTIONAL: case SW_T_BOOL: case SW_T_C_CHAR: case SW_T_UINT8: case SW_T_UINT16: case SW_T_UINT32: case SW_T_INT32: case SW_T_STRING: case SW_T_SUBSTRING: case SW_T_CHARACTER: case SW_T_URL: case SW_T_UUID: case SW_T_DATE: case SW_T_INT64: case SW_T_UINT64:
        case SW_T_URL_PROTOCOL_CLASS: case SW_T_CONTINUATION: case SW_T_DATA: case SW_T_STRUCT: case SW_T_ENUM: case SW_T_DOUBLE: case SW_T_FLOAT: case SW_T_ANY: case SW_T_VALUE_ARRAY: case SW_T_DICT: case SW_T_PROTOCOL:
            return sw_type_intern(p, SW_T_VALUE_ARRAY, 0, elem);
        default: break;
        }
    }
    sw_die(line, "unsupported array element type");
    return -1;
}

int sw_active_type(SwiftParser *p, const char *name) {
    if (!strcmp(name, "Element") && p->type_scope >= 0 &&
        p->types[p->type_scope].kind == SW_T_VALUE_ARRAY)
        return p->types[p->type_scope].inner;
    if (p->type_gen_active >= 0) {
        SwGenericType *g = &p->gen_types[p->type_gen_active];
        for (int i = 0; i < g->ntypes; i++)
            if (!strcmp(name, g->tnames[i])) return p->type_gen_active_types[i];
    }
    if (p->gen_active_generic >= 0) {
        SwGeneric *g = &p->generics[p->gen_active_generic];
        for (int i = 0; i < g->ntypes; i++)
            if (!strcmp(name, g->tnames[i])) return p->gen_active_types[i];
    }
    return -1;
}

/* Keep zero for no arguments and type+1 for one. Longer signatures
 * intern the remaining parameters without conflating them with tuples. */
int sw_callback_parameters(SwiftParser *p, const int *types, int n) {
    if (!n) return 0;
    int tail = types[n-1];
    for (int i = n - 2; i >= 0; i--)
        tail = sw_type_intern(p, SW_T_PARAM_LIST, types[i], tail);
    return tail + 1;
}

/* Each concrete Result pair has the ordinary two-case enum layout.
 * The internal spelling cannot collide with a source identifier. */
static int sw_result_type(SwiftParser *p, int line) {
    sw_expect_sym(p, "<");
    int success = sw_parse_type(p);
    sw_expect_sym(p, ",");
    int failure = sw_parse_type(p);
    sw_expect_sym(p, ">");
    if (sw_type_has_param(p, success) || sw_type_has_param(p, failure))
        sw_die(line, "Result requires concrete type arguments");
    SwProtocol *error = sw_protocol_requirement(p, "Error", line);
    if (failure != error->type_id && !sw_type_conforms(p, failure, (int)(error - p->protocols)))
        sw_die(line, "Result failure type must conform to Error");
    char name[48];
    snprintf(name, sizeof(name), "Result<%d,%d>", success, failure);
    SwEnum *en = sw_enum_find(p, name);
    if (en) return en->type_id;
    if (p->enum_count == SW_MAX_ENUMS) sw_die(line, "too many enums");
    int idx = p->enum_count++;
    en = &p->enums[idx];
    memset(en, 0, sizeof(*en));
    strcpy(en->name, name);
    en->type_id = sw_type_intern(p, SW_T_ENUM, idx, 0);
    en->decl_line = line;
    en->pending_layout = en->has_payload = 1;
    en->ncases = 2;
    for (int i = 0; i < 2; i++) {
        SwEnumCase *ec = &en->cases[i];
        strcpy(ec->name, i ? "failure" : "success");
        ec->value = i;
        ec->nfields = 1;
        ec->field_types[0] = i ? failure : success;
    }
    return en->type_id;
}

int sw_parse_base_type(SwiftParser *p) {
    int line = p->lex.t.line;
    sw_nest_enter(p, line);
    int t;
    int isolated = 0, sendable = 0;
    while (sw_accept_sym(p, "@")) {
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "MainActor")) {
            if (isolated) sw_die(line, "duplicate @MainActor");
            isolated = 1;
        } else if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "Sendable")) {
            if (sendable) sw_die(line, "duplicate @Sendable");
            sendable = 1;
        } else sw_die(line, "expected @Sendable or @MainActor function type");
        sw_next(&p->lex);
    }
    int attributed = isolated || sendable;
    if (attributed && (p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, "(")))
        sw_die(line, "expected a function type");
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "[")) {
        sw_next(&p->lex);
        int elem = sw_parse_type(p);
        if (sw_accept_sym(p, ":")) {
            int value = sw_parse_type(p);
            sw_expect_sym(p, "]");
            t = p->generic_decl >= 0 && sw_type_has_param(p, value)
                ? sw_type_intern(p, SW_T_DICT, elem, value) : sw_dict_type(p, elem, value, line);
        } else {
            sw_expect_sym(p, "]");
            if ((p->generic_type_decl >= 0 || p->generic_decl >= 0) && sw_is_param(p, elem)) {
                /* A specialization may use either Int array storage or
                 * flattened value elements. Choose after substitution. */
                t = sw_type_intern(p, SW_T_VALUE_ARRAY, 0, elem);
            } else {
                t = sw_array_type(p, elem, line);
            }
        }
    } else if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
        sw_next(&p->lex);
        int parts[SW_MAX_STRUCT_FIELDS];
        char labels[SW_MAX_STRUCT_FIELDS][48];
        int byref = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "inout");
        if (byref) sw_next(&p->lex);
        int requires_function = 0;
        int n = 0;
        if (!sw_accept_sym(p, ")")) {
            do {
                if (n == SW_MAX_STRUCT_FIELDS) sw_die(line, "tuple has too many elements");
                /* Function types may document local parameter names, but
                 * those names do not participate in calls or type identity. */
                if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "_")) {
                    sw_next(&p->lex);
                    if (p->lex.t.kind != SW_ID) sw_die(line, "expected callback parameter name");
                    sw_next(&p->lex);
                    sw_expect_sym(p, ":");
                    snprintf(labels[n], 48, "%d", n);
                    requires_function = 1;
                } else sw_tuple_label(p, labels, n);
                int escaping = sw_escaping_attribute(p);
                parts[n] = sw_parse_type(p);
                if (escaping) {
                    SwTKind kind = p->types[parts[n]].kind;
                    if (kind != SW_T_CALLBACK && kind != SW_T_MAIN_CALLBACK && kind != SW_T_INOUT_CALLBACK)
                        sw_die(line, "@escaping requires a function type");
                    requires_function = 1;
                }
                n++;
            } while (sw_accept_sym(p, ","));
            sw_expect_sym(p, ")");
        }
        if (n == 1 && sw_is_id_start(labels[0][0]))
            sw_die(line, "a labeled tuple needs multiple elements");
        int async = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "async");
        if (async) sw_next(&p->lex);
        int throwing = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "throws");
        if (throwing) {
            sw_next(&p->lex);
            (void)sw_thrown_type(p, line);
        }
        int effects = (async ? SW_ASYNC : 0) | (throwing ? SW_THROWS : 0);
        if (byref || attributed || effects || (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "->"))) {
            sw_expect_sym(p, "->");
            int result;
            if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "Void")) {
                sw_next(&p->lex);
                result = sw_type_intern(p, SW_T_UNIT, 0, 0);
            } else {
                result = sw_parse_type(p);
                /* Layout may still be pending for a later value type.
                 * Validate the result buffer when emitting the call. */
            }
            if (effects) result = sw_type_intern(p, SW_T_EFFECT_RESULT, effects, result);
            /* Zero means no parameter. Int itself has type id zero. */
            if (byref && (n != 1 || (!sw_is_struct(p, parts[0]) && p->types[parts[0]].kind != SW_T_DICT)))
                sw_die(line, "inout callback requires a concrete struct or dictionary");
            if (isolated && byref) sw_die(line, "inout main actor callbacks are unsupported");
            t = sw_type_intern(p, byref ? SW_T_INOUT_CALLBACK : isolated ? SW_T_MAIN_CALLBACK : SW_T_CALLBACK,
                               sw_callback_parameters(p, parts, n), result);
        } else {
            if (requires_function) sw_die(line, "parameter attributes and local names require a function type");
            if (p->generic_decl >= 0 || p->generic_type_decl >= 0) {
                for (int i = 0; i < n; i++)
                    if (sw_is_param(p, parts[i]))
                        sw_die(line, "tuple with a generic type parameter is not in the S8a subset");
            }
            t = !n ? sw_type_intern(p, SW_T_UNIT, 0, 0) :
                n == 1 ? parts[0] : sw_tuple_type(p, parts, labels, n, line);
        }
    } else {
        if (p->lex.t.kind != SW_ID)
            sw_die(line, "expected a type name");
        char name[SW_QUALIFIED_NAME_SIZE];
        cf_str_copy(name, sizeof(name), p->lex.t.text);
        sw_next(&p->lex);
        int resolved = 0;
        int decl_param_idx = -1;
        int decl_outer = 0;
        t = sw_active_type(p, name);
        int active_resolved = t >= 0;
        resolved = active_resolved;
        if (!resolved && p->generic_type_decl >= 0) {
            SwGenericType *gd = &p->gen_types[p->generic_type_decl];
            for (int i = 0; i < gd->ntypes; i++)
                if (!strcmp(name, gd->tnames[i])) {
                    t = sw_type_intern(p, SW_T_PARAM, i, 0);
                    resolved = 1;
                    decl_param_idx = i;
                    decl_outer = 1;
                    break;
                }
        }
        if (!resolved && p->generic_decl >= 0) {
            SwGeneric *gd = &p->generics[p->generic_decl];
            for (int i = 0; i < gd->ntypes; i++)
                if (!strcmp(name, gd->tnames[i])) {
                    t = sw_type_intern(p, SW_T_PARAM, i, 0);
                    resolved = 1;
                    decl_param_idx = i;
                    break;
                }
        }
        if (!resolved && p->protocol_decl >= 0) {
            SwProtocol *pr = &p->protocols[p->protocol_decl];
            for (int i = 0; i < pr->nbindings; i++)
                if (!strcmp(name, pr->binding_names[i])) {
                    t = pr->binding_types[i];
                    resolved = 1;
                    break;
                }
            for (int i = 0; i < pr->nassocs; i++)
                if (!strcmp(name, pr->assoc_names[i])) {
                    t = sw_type_intern(p, SW_T_ASSOC, p->protocol_decl, i);
                    resolved = 1;
                    break;
                }
        }
        if (resolved && p->lex.t.kind == SW_SYM &&
            !strcmp(p->lex.t.text, ".")) {
            SwLexer dot = p->lex;
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID)
                sw_die(p->lex.t.line, "expected an associated type name after '.'");
            char aname[48];
            cf_str_copy(aname, sizeof(aname), p->lex.t.text);
            int aline = p->lex.t.line;
            sw_next(&p->lex);
            if (!strcmp(aname, "self")) p->lex = dot;
            else if (!strcmp(aname, "Type")) {
                t = sw_type_intern(p, SW_T_METATYPE, 0, t);
            } else if (decl_param_idx >= 0) {
                int ncon = 0;
                const int *con = NULL;
                if (decl_outer && p->generic_type_decl >= 0) {
                    SwGenericType *gd = &p->gen_types[p->generic_type_decl];
                    ncon = gd->nconstraints[decl_param_idx];
                    con = gd->constraints[decl_param_idx];
                } else if (!decl_outer && p->generic_decl >= 0) {
                    SwGeneric *gd = &p->generics[p->generic_decl];
                    ncon = gd->nconstraints[decl_param_idx];
                    con = gd->constraints[decl_param_idx];
                }
                int proto = -1, assoc = -1;
                if (!sw_find_param_assoc(p, ncon, con, aname, &proto, &assoc))
                    sw_die(aline,
                           "associated type '%s' is not declared by constraints of generic parameter '%s'",
                           aname, name);
                t = sw_type_intern(p, SW_T_ASSOC_PARAM, decl_param_idx,
                                   proto * 32 + assoc);
            } else if (active_resolved) {
                int at = sw_find_alias_type(p, t, aname);
                if (at < 0)
                    sw_die(aline, "type has no associated type '%s'", aname);
                t = at;
            } else {
                sw_die(aline, "unexpected associated type access");
            }
        }
        if (!resolved && !strcmp(name, "Self") &&
            (sw_is_enum(p, p->type_scope) || sw_is_struct(p, p->type_scope))) {
            t = p->type_scope;
            resolved = 1;
        }
        if (!resolved) sw_qualify_type(p, name, sizeof(name));
        if (!resolved && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")) {
            SwActor *actor = sw_actor_find(p, name);
            SwClass *cd = sw_class_find(p, name);
            if (actor || cd) {
                int owner = actor ? actor->type_id : cd->type_id;
                SwLexer look = p->lex;
                sw_next(&look);
                int alias = look.t.kind == SW_ID ? sw_find_alias_type(p, owner, look.t.text) : -1;
                if (alias >= 0) {
                    t = alias;
                    resolved = 1;
                    sw_next(&look);
                    p->lex = look;
                }
            }
        }
        if (!resolved && p->imports_appkit && !strcmp(name, "NSPasteboard") && sw_accept_sym(p, ".")) {
            sw_expect_word(p, "PasteboardType");
            t = sw_type_intern(p, SW_T_PASTEBOARD_TYPE, 0, 0);
            resolved = 1;
        }
        if (!resolved && p->imports_foundation && !strcmp(name, "NSAttributedString") && sw_accept_sym(p, ".")) {
            sw_expect_word(p, "Key");
            t = sw_type_intern(p, SW_T_ATTRIBUTE_KEY, 0, 0);
            resolved = 1;
        }
        if (!resolved && !strcmp(name, "ContinuousClock") && cf_target_darwin()) {
            SwTKind kind = SW_T_CLOCK;
            if (sw_accept_sym(p, ".")) {
                if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "Instant"))
                    sw_die(line, "expected ContinuousClock.Instant");
                sw_next(&p->lex);
                kind = SW_T_INSTANT;
            }
            t = sw_type_intern(p, kind, 0, 0);
            resolved = 1;
        }
        if (!resolved && !strcmp(name, "Unicode") && sw_accept_sym(p, ".")) {
            if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "Scalar"))
                sw_die(line, "expected Unicode.Scalar");
            sw_next(&p->lex);
            t = sw_type_intern(p, SW_T_SCALAR, 0, 0);
            resolved = 1;
        }
        if (!resolved && !(g_cf.cli_flags & CLI_VERILOG) &&
            (!strcmp(name, "UnsafePointer") || !strcmp(name, "UnsafeMutablePointer"))) {
            sw_expect_sym(p, "<");
            /* Match the opaque handle ABI used by the C prototype importer.
             * An incomplete struct is never available as a by-value type. */
            int handle = 0;
            if (p->lex.t.kind == SW_ID)
                for (int i = 0; i < p->c_handle_count; i++)
                    if (!strcmp(p->lex.t.text, p->c_handles[i])) { handle = 1; break; }
            if (handle) {
                sw_next(&p->lex);
                t = sw_type_intern(p, SW_T_OPAQUE_POINTER, 0, 0);
            } else {
                int pointee = sw_parse_type(p);
                t = sw_type_intern(p, SW_T_C_POINTER, !strcmp(name, "UnsafeMutablePointer"), pointee);
            }
            sw_expect_sym(p, ">");
            resolved = 1;
        }
        if (!resolved && (!strcmp(name, "ArraySlice") || !strcmp(name, "Span"))) {
            int span = !strcmp(name, "Span");
            sw_expect_sym(p, "<");
            int elem = sw_parse_type(p);
            sw_expect_sym(p, ">");
            if (!span && p->types[elem].kind == SW_T_SCALAR)
                t = sw_type_intern(p, SW_T_SCALAR_SLICE, 0, 0);
            else {
                int array = sw_array_type(p, elem, line);
                if (p->types[array].kind != SW_T_VALUE_ARRAY || sw_managed_type(p, elem))
                    sw_die(line, "%s requires immutable value array storage", name);
                t = sw_type_intern(p, SW_T_VALUE_SLICE, span, elem);
            }
            resolved = 1;
        }
        if (!resolved && !strcmp(name, "String") && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")) {
            SwLexer look = p->lex;
            sw_next(&look);
            if (look.t.kind == SW_ID && !strcmp(look.t.text, "Index")) {
                sw_next(&look);
                p->lex = look;
                t = sw_type_intern(p, SW_T_STRING_INDEX, 0, 0);
                resolved = 1;
            }
        }
        if (!resolved && !strcmp(name, "Unmanaged")) {
            sw_expect_sym(p, "<");
            int object = sw_parse_type(p);
            if (!sw_is_class(p, object)) sw_die(line, "Unmanaged requires a class");
            sw_expect_sym(p, ">");
            t = sw_type_intern(p, SW_T_UNMANAGED, 0, object);
            resolved = 1;
        }
        if (!resolved && (!strcmp(name, "Range") || !strcmp(name, "ClosedRange")) && sw_lexical_alias(p, name) < 0) {
            sw_expect_sym(p, "<");
            int bound = sw_parse_type(p);
            if (bound != SW_TYPE_INT && bound != SW_TYPE_DOUBLE && bound != SW_TYPE_FLOAT &&
                p->types[bound].kind != SW_T_UINT32 && p->types[bound].kind != SW_T_STRING_INDEX)
                sw_die(line, "range bounds must be Int, UInt32, Float, Double or String.Index");
            sw_expect_sym(p, ">");
            t = sw_type_intern(p, SW_T_RANGE, bound, !strcmp(name, "ClosedRange"));
            resolved = 1;
        }
        if (!resolved && !strcmp(name, "KeyedDecodingContainer")) {
            sw_expect_sym(p, "<");
            int key = sw_parse_type(p);
            sw_expect_sym(p, ">");
            if (!sw_is_param(p, key) && !(sw_is_enum(p, key) && p->enums[p->types[key].ref].coding_key))
                sw_die(line, "KeyedDecodingContainer requires a CodingKey");
            t = sw_type_intern(p, SW_T_KEYED_DECODING, 0, key);
            resolved = 1;
        }
        if (!resolved && !strcmp(name, "Set")) {
            sw_expect_sym(p, "<");
            t = sw_set_type(p, sw_parse_type(p), line);
            sw_expect_sym(p, ">");
            resolved = 1;
        }
        if (!resolved && cf_target_darwin() &&
            (!strcmp(name, "AsyncStream") || !strcmp(name, "AsyncThrowingStream"))) {
            t = sw_stream_type(p, !strcmp(name, "AsyncThrowingStream"), 1, line);
            resolved = 1;
        }
        if (!resolved && !strcmp(name, "KeyPath") && !sw_gen_type_find(p, name)) {
            sw_expect_sym(p, "<");
            int root = sw_parse_type(p);
            sw_expect_sym(p, ",");
            int value = sw_parse_type(p);
            sw_expect_sym(p, ">");
            t = sw_type_intern(p, SW_T_KEY_PATH, root, value);
            resolved = 1;
        }
        if (!resolved && p->imports_foundation && !strcmp(name, "NSHashTable") && !sw_gen_type_find(p, name)) {
            sw_expect_sym(p, "<");
            int elem = sw_parse_type(p);
            if (p->types[elem].kind != SW_T_NS_VIEW && !(sw_is_class(p, elem) && p->classes[p->types[elem].ref].view_dealloc &&
                !p->classes[p->types[elem].ref].appkit_controller))
                sw_die(line, "NSHashTable requires a native view element");
            sw_expect_sym(p, ">");
            t = sw_type_intern(p, SW_T_HASH_TABLE, 0, elem);
            resolved = 1;
        }
        if (!resolved && p->imports_foundation && !strcmp(name, "NSMapTable") && !sw_gen_type_find(p, name)) {
            sw_expect_sym(p, "<");
            sw_expect_word(p, "AnyObject");
            sw_expect_sym(p, ",");
            int value = sw_parse_type(p);
            if (!sw_objc_kind(p->types[value].kind)) sw_die(line, "NSMapTable requires Objective-C values");
            sw_expect_sym(p, ">");
            t = sw_type_intern(p, SW_T_MAP_TABLE, 0, value);
            resolved = 1;
        }
        int lanes = resolved ? 0 : sw_simd_width(p, name);
        if (lanes) {
            t = sw_simd_type(p, lanes, line);
            resolved = 1;
        }
        if (!resolved && !strcmp(name, "Result") && p->lex.t.kind == SW_SYM &&
            !strcmp(p->lex.t.text, "<") && !sw_gen_type_find(p, name) && sw_named_type(p, name) < 0) {
            t = sw_result_type(p, line);
            resolved = 1;
        }
        if (!resolved && cf_target_darwin() && (!strcmp(name, "CheckedContinuation") || !strcmp(name, "Task"))) {
            SwTKind kind = !strcmp(name, "Task") ? SW_T_TASK : SW_T_CONTINUATION;
            t = sw_async_handle_type(p, kind, line);
            resolved = 1;
        }
        if (!resolved) {
            SwGenericType *gt = !strcmp(name, "Self") && p->generic_type_decl >= 0
                ? &p->gen_types[p->generic_type_decl] : sw_gen_type_find(p, name);
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<")) {
                if (!gt)
                    sw_die(line, "'%s' is not a generic type", name);
                sw_next(&p->lex);
                int args[SW_MAX_GEN_PARAMS];
                int nargs = 0, dependent = 0;
                for (;;) {
                    if (nargs == SW_MAX_GEN_PARAMS)
                        sw_die(line, "too many type arguments");
                    int at = sw_parse_type(p);
                    dependent |= sw_type_has_param(p, at);
                    if (dependent && p->generic_decl < 0 && p->generic_type_decl < 0)
                        sw_die(line,
                               "generic type argument containing a type parameter is not in the S8c subset");
                    args[nargs++] = at;
                    if (!sw_accept_sym(p, ",")) break;
                }
                sw_expect_sym(p, ">");
                if (nargs != gt->ntypes)
                    sw_die(line,
                           "generic type '%s' expects %d type arguments, got %d",
                           gt->name, gt->ntypes, nargs);
                /* Keep the application symbolic until the method's own
                 * type arguments have been inferred at a call site. */
                t = dependent ? sw_type_intern(p, SW_T_APPLICATION, (int)(gt - p->gen_types),
                                               sw_callback_parameters(p, args, nargs) - 1)
                              : sw_instantiate_generic_type(p, gt, args, nargs, line);
            } else if (gt && p->generic_type_decl == (int)(gt - p->gen_types)) {
                /* Self or the bare type name in its own signature means the current specialization. */
                int args[SW_MAX_GEN_PARAMS];
                for (int i = 0; i < gt->ntypes; i++) args[i] = sw_type_intern(p, SW_T_PARAM, i, 0);
                t = sw_type_intern(p, SW_T_APPLICATION, p->generic_type_decl,
                                   sw_callback_parameters(p, args, gt->ntypes) - 1);
            } else if (gt) {
                sw_die(line,
                       "generic type '%s' requires type arguments in the S8c subset",
                       name);
            } else {
                t = sw_type_lookup(p, name, line);
                if (p->types[t].kind == SW_T_PROTOCOL &&
                    p->protocols[p->types[t].ref].nassocs > 0)
                    sw_die(line,
                           "protocol '%s' has associated types and cannot be used as an existential type in the S8d subset",
                           p->protocols[p->types[t].ref].name);
            }
        }
    }
    sw_nest_leave(p);
    return t;
}

int sw_parse_type(SwiftParser *p) {
    int line = p->lex.t.line;
    int existential = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "any");
    if (existential) {
        sw_next(&p->lex);
    }
    SwLexer qualified = p->lex;
    int swift_error = 0;
    if (qualified.t.kind == SW_ID && !strcmp(qualified.t.text, "Swift")) {
        sw_next(&qualified);
        if (qualified.t.kind == SW_SYM && !strcmp(qualified.t.text, ".")) {
            sw_next(&qualified);
            swift_error = qualified.t.kind == SW_ID && !strcmp(qualified.t.text, "Error");
        }
    }
    if (existential && !swift_error) {
        /* Explicit any identifies a protocol even when its declaration
         * follows a stored property that uses it. */
        if (p->collecting_declarations && p->lex.t.kind == SW_ID &&
            sw_named_type(p, p->lex.t.text) < 0) {
            SwProtocol *pr = sw_new_protocol(p, p->lex.t.text, line);
            pr->unresolved_line = line;
        }
    }
    int t;
    if (swift_error) {
        p->lex = qualified;
        sw_next(&p->lex);
        t = sw_protocol_requirement(p, "Error", line)->type_id;
    } else t = sw_parse_base_type(p);
    if (t >= 0 && p->types[t].kind == SW_T_COCOA_ERROR && sw_accept_sym(p, ".")) {
        sw_expect_word(p, "Code");
        t = sw_type_intern(p, SW_T_COCOA_CODE, 0, 0);
    }
    if (t >= 0 && p->types[t].kind == SW_T_URL_ERROR && sw_accept_sym(p, ".")) {
        if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "Code")) sw_die(line, "expected URLError.Code");
        sw_next(&p->lex);
        t = sw_type_intern(p, SW_T_URL_ERROR_CODE, 0, 0);
    }
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind == SW_ID && !strcmp(look.t.text, "Type")) {
            t = sw_type_intern(p, SW_T_METATYPE, 0, t);
            sw_next(&look);
            p->lex = look;
        }
    }
    if (existential && t >= 0 && (p->types[t].kind == SW_T_DECODER || p->types[t].kind == SW_T_ENCODER)) existential = 0;
    if (existential && !sw_is_protocol(p, t))
        sw_die(line, "'any' requires a protocol type");
    if (existential) p->protocols[p->types[t].ref].existential_line = line;
    while (p->lex.t.kind == SW_SYM &&
           (!strcmp(p->lex.t.text, "?") || !strcmp(p->lex.t.text, "!") ||
            !strcmp(p->lex.t.text, "??"))) {
        int twice = !strcmp(p->lex.t.text, "??");
        sw_next(&p->lex);
        t = sw_type_intern(p, SW_T_OPTIONAL, 0, t);
        if (twice) t = sw_type_intern(p, SW_T_OPTIONAL, 0, t);
    }
    return t;
}



void sw_type_display(SwiftParser *p, int t, char *out, size_t cap) {
    if (t < 0) { snprintf(out, cap, "Unknown"); return; }
    SwType *ty = &p->types[t];
    if (ty->kind == SW_T_INT) snprintf(out, cap, "Int");
    else if (ty->kind == SW_T_ANY) snprintf(out, cap, "Any");
    else if (ty->kind == SW_T_OBJC_BOOL) snprintf(out, cap, "ObjCBool");
    else if (ty->kind == SW_T_NSNULL) snprintf(out, cap, "NSNull");
    else if (ty->kind == SW_T_FLOAT) snprintf(out, cap, "Float");
    else if (ty->kind == SW_T_DOUBLE) snprintf(out, cap, "Double");
    else if (ty->kind == SW_T_C_CHAR) snprintf(out, cap, "Int8");
    else if (ty->kind == SW_T_UINT8) snprintf(out, cap, "UInt8");
    else if (ty->kind == SW_T_INT64) snprintf(out, cap, "Int64");
    else if (ty->kind == SW_T_INT32) snprintf(out, cap, "Int32");
    else if (ty->kind == SW_T_UINT16) snprintf(out, cap, "UInt16");
    else if (ty->kind == SW_T_UINT32) snprintf(out, cap, "UInt32");
    else if (ty->kind == SW_T_UINT64) snprintf(out, cap, "UInt64");
    else if (ty->kind == SW_T_BOOL) snprintf(out, cap, "Bool");
    else if (ty->kind == SW_T_STRING) snprintf(out, cap, "String");
    else if (ty->kind == SW_T_SCALAR) snprintf(out, cap, "Unicode.Scalar");
    else if (ty->kind == SW_T_SCALAR_ARRAY) snprintf(out, cap, "[Unicode.Scalar]");
    else if (ty->kind == SW_T_SCALAR_VIEW) snprintf(out, cap, "String.UnicodeScalarView");
    else if (ty->kind == SW_T_VALUE_SLICE) {
        char elem[64];
        sw_type_display(p, ty->inner, elem, sizeof(elem));
        snprintf(out, cap, "%s<%s>", ty->ref ? "Span" : "ArraySlice", elem);
    }
    else if (ty->kind == SW_T_SCALAR_SLICE) snprintf(out, cap, "ArraySlice<Unicode.Scalar>");
    else if (ty->kind == SW_T_CHARACTER_SET) snprintf(out, cap, "CharacterSet");
    else if (ty->kind == SW_T_CHARACTER) snprintf(out, cap, "Character");
    else if (ty->kind == SW_T_REGEX) snprintf(out, cap, "Regex");
    else if (ty->kind == SW_T_KEYED_DECODING) {
        char key[64];
        sw_type_display(p, ty->inner, key, sizeof(key));
        snprintf(out, cap, "KeyedDecodingContainer<%s>", key);
    }
    else if (ty->kind == SW_T_JSON_DECODER) snprintf(out, cap, "JSONDecoder");
    else if (ty->kind == SW_T_JSON_ENCODER) snprintf(out, cap, "JSONEncoder");
    else if (ty->kind == SW_T_C_POINTER) {
        char inner[48];
        sw_type_display(p, ty->inner, inner, sizeof(inner));
        snprintf(out, cap, "Unsafe%sPointer<%s>", ty->ref ? "Mutable" : "", inner);
    }
    else if (ty->kind == SW_T_RAW_BUFFER) snprintf(out, cap, "%s", ty->ref ? "UnsafeMutableRawBufferPointer" : "UnsafeRawBufferPointer");
    else if (ty->kind == SW_T_RAW_POINTER) snprintf(out, cap, "%s", ty->ref ? "UnsafeMutableRawPointer" : "UnsafeRawPointer");
    else if (ty->kind == SW_T_UNMANAGED)
        snprintf(out, cap, "Unmanaged<%s>", p->classes[p->types[ty->inner].ref].name);
    else if (ty->kind == SW_T_OPAQUE_POINTER) snprintf(out, cap, "OpaquePointer");
    else if (ty->kind == SW_T_TIMER) snprintf(out, cap, "%s", ty->ref ? "DispatchSourceRead" : "DispatchSourceTimer");
    else if (ty->kind == SW_T_WORK_ITEM) snprintf(out, cap, "DispatchWorkItem");
    else if (ty->kind == SW_T_QUEUE) snprintf(out, cap, "DispatchQueue");
    else if (ty->kind == SW_T_PIPE) snprintf(out, cap, "Pipe");
    else if (ty->kind == SW_T_NS_REGEX) snprintf(out, cap, "NSRegularExpression");
    else if (ty->kind == SW_T_FILE_MANAGER) snprintf(out, cap, "FileManager");
    else if (ty->kind == SW_T_HASH_TABLE) snprintf(out, cap, "NSHashTable");
    else if (ty->kind == SW_T_MAP_TABLE) snprintf(out, cap, "NSMapTable");
    else if (ty->kind == SW_T_LOGGER) snprintf(out, cap, "Logger");
    else if (ty->kind == SW_T_MTK_LOADER) snprintf(out, cap, "MTKTextureLoader");
    else if (ty->kind == SW_T_MTL_BUFFER) snprintf(out, cap, "MTLBuffer");
    else if (ty->kind == SW_T_MTL_DEVICE) snprintf(out, cap, "MTLDevice");
    else if (ty->kind == SW_T_MTL_TEXTURE) snprintf(out, cap, "MTLTexture");
    else if (ty->kind == SW_T_MTL_DESCRIPTOR) snprintf(out, cap, "MTLTextureDescriptor");
    else if (ty->kind == SW_T_CF_ARRAY) snprintf(out, cap, "CFArray");
    else if (ty->kind == SW_T_CV_DISPLAY_LINK) snprintf(out, cap, "CVDisplayLink");
    else if (ty->kind == SW_T_NS_COLOR) snprintf(out, cap, "NSColor");
    else if (ty->kind == SW_T_NS_FONT) snprintf(out, cap, "NSFont");
    else if (ty->kind == SW_T_NS_OBJECT_PROTOCOL) snprintf(out, cap, "NSObjectProtocol");
    else if (ty->kind == SW_T_NS_CURSOR) snprintf(out, cap, "NSCursor");
    else if (ty->kind == SW_T_NS_ALERT) snprintf(out, cap, "NSAlert");
    else if (ty->kind == SW_T_NS_MENU_ITEM) snprintf(out, cap, "NSMenuItem");
    else if (ty->kind == SW_T_NS_RESPONDER) snprintf(out, cap, "NSResponder");
    else if (ty->kind == SW_T_NS_PATH) snprintf(out, cap, "NSBezierPath");
    else if (ty->kind == SW_T_CG_CONTEXT) snprintf(out, cap, "CGContext");
    else if (ty->kind == SW_T_NS_CONTEXT) snprintf(out, cap, "NSGraphicsContext");
    else if (ty->kind == SW_T_NS_IMAGE) snprintf(out, cap, "NSImage");
    else if (ty->kind == SW_T_NS_SCREEN) snprintf(out, cap, "NSScreen");
    else if (ty->kind == SW_T_NS_WINDOW) snprintf(out, cap, "NSWindow");
    else if (ty->kind == SW_T_NS_EVENT) snprintf(out, cap, "NSEvent");
    else if (ty->kind == SW_T_NS_APPLICATION) snprintf(out, cap, "NSApplication");
    else if (ty->kind == SW_T_UT_TYPE) snprintf(out, cap, "UTType");
    else if (ty->kind == SW_T_PROCESS) snprintf(out, cap, "Process");
    else if (ty->kind == SW_T_INPUT_STREAM) snprintf(out, cap, "InputStream");
    else if (ty->kind == SW_T_FILE_HANDLE) snprintf(out, cap, "FileHandle");
    else if (ty->kind == SW_T_URL_TASK) snprintf(out, cap, "URLSessionTask");
    else if (ty->kind == SW_T_URL_DATA_TASK) snprintf(out, cap, "URLSessionDataTask");
    else if (ty->kind == SW_T_URL_CHALLENGE) snprintf(out, cap, "URLAuthenticationChallenge");
    else if (ty->kind == SW_T_URL_CREDENTIAL) snprintf(out, cap, "URLCredential");
    else if (ty->kind == SW_T_SESSION_CONFIGURATION) snprintf(out, cap, "URLSessionConfiguration");
    else if (ty->kind == SW_T_URL_SESSION) snprintf(out, cap, "URLSession");
    else if (ty->kind == SW_T_COCOA_ERROR) snprintf(out, cap, "CocoaError");
    else if (ty->kind == SW_T_COCOA_CODE) snprintf(out, cap, "CocoaError.Code");
    else if (ty->kind == SW_T_NS_ERROR) snprintf(out, cap, "NSError");
    else if (ty->kind == SW_T_URL_ERROR) snprintf(out, cap, "URLError");
    else if (ty->kind == SW_T_URL_ERROR_CODE) snprintf(out, cap, "URLError.Code");
    else if (ty->kind == SW_T_HTTP_RESPONSE) snprintf(out, cap, "HTTPURLResponse");
    else if (ty->kind == SW_T_URL_RESPONSE) snprintf(out, cap, "URLResponse");
    else if (ty->kind == SW_T_URL_COMPONENTS) snprintf(out, cap, "URLComponents");
    else if (ty->kind == SW_T_URL_REQUEST) snprintf(out, cap, "URLRequest");
    else if (ty->kind == SW_T_URL) snprintf(out, cap, "URL");
    else if (ty->kind == SW_T_DATE_INTERVAL) snprintf(out, cap, "DateInterval");
    else if (ty->kind == SW_T_DATE_FORMATTER) snprintf(out, cap, "%sDateFormatter", ty->ref ? "ISO8601" : "");
    else if (ty->kind == SW_T_TIME_ZONE) snprintf(out, cap, "TimeZone");
    else if (ty->kind == SW_T_LOCALE) snprintf(out, cap, "Locale");
    else if (ty->kind == SW_T_CALENDAR) snprintf(out, cap, "Calendar");
    else if (ty->kind == SW_T_DATE) snprintf(out, cap, "Date");
    else if (ty->kind == SW_T_STRING_INDICES) snprintf(out, cap, "String.Indices");
    else if (ty->kind == SW_T_STRING_INDEX) snprintf(out, cap, "String.Index");
    else if (ty->kind == SW_T_SUBSTRING) snprintf(out, cap, "Substring");
    else if (ty->kind == SW_T_RANGE) snprintf(out, cap, "%sRange<%s>", ty->inner ? "Closed" : "",
                                             ty->ref == SW_TYPE_DOUBLE ? "Double" : ty->ref == SW_TYPE_FLOAT ? "Float" :
                                             ty->ref == SW_TYPE_INT ? "Int" : p->types[ty->ref].kind == SW_T_UINT32 ? "UInt32" : "String.Index");
    else if (ty->kind == SW_T_NS_CODER)
        snprintf(out, cap, "%s", ty->ref == 1 ? "NSKeyedArchiver" : ty->ref == 2 ? "NSKeyedUnarchiver" : "NSCoder");
    else if (ty->kind == SW_T_CA_LAYER) snprintf(out, cap, "%s", ty->ref ? "CAMetalLayer" : "CALayer");
    else if (ty->kind == SW_T_NS_VIEW) snprintf(out, cap, "%s", sw_view_type_name(ty->ref));
    else if (ty->kind == SW_T_ATTRIBUTED_STRING) snprintf(out, cap, "%s", ty->ref ? "NSMutableAttributedString" : "NSAttributedString");
    else if (ty->kind == SW_T_SELECTOR) snprintf(out, cap, "Selector");
    else if (ty->kind == SW_T_DISPATCH_TIME) snprintf(out, cap, "DispatchTime");
    else if (ty->kind == SW_T_OBJECT_ID) snprintf(out, cap, "ObjectIdentifier");
    else if (ty->kind == SW_T_NS_DRAG_INFO) snprintf(out, cap, "NSDraggingInfo");
    else if (ty->kind == SW_T_NS_PASTEBOARD) snprintf(out, cap, "NSPasteboard");
    else if (ty->kind == SW_T_PASTEBOARD_TYPE) snprintf(out, cap, "NSPasteboard.PasteboardType");
    else if (ty->kind == SW_T_ATTRIBUTE_KEY) snprintf(out, cap, "NSAttributedString.Key");
    else if (ty->kind == SW_T_USER_INFO_KEY) snprintf(out, cap, "CodingUserInfoKey");
    else if (ty->kind == SW_T_UUID) snprintf(out, cap, "UUID");
    else if (ty->kind == SW_T_CLOCK) snprintf(out, cap, "ContinuousClock");
    else if (ty->kind == SW_T_INSTANT) snprintf(out, cap, "ContinuousClock.Instant");
    else if (ty->kind == SW_T_DURATION) snprintf(out, cap, "Duration");
    else if (ty->kind == SW_T_MUTABLE_STRING) snprintf(out, cap, "NSMutableString");
    else if (ty->kind == SW_T_NSSTRING) snprintf(out, cap, "NSString");
    else if (ty->kind == SW_T_LOCK) snprintf(out, cap, "%s", ty->ref ? "NSRecursiveLock" : "NSLock");
    else if (ty->kind == SW_T_ARRAY) snprintf(out, cap, "[Int]");
    else if (ty->kind == SW_T_VALUE_ARRAY) {
        char element[48];
        sw_type_display(p, ty->inner, element, sizeof(element));
        snprintf(out, cap, "[%s]", element);
    }
    else if (ty->kind == SW_T_OPTIONAL) {
        char inner[48];
        sw_type_display(p, ty->inner, inner, sizeof(inner));
        snprintf(out, cap, "%s?", inner);
    } else if (ty->kind == SW_T_STRUCT) {
        SwStruct *sd = &p->structs[ty->ref];
        snprintf(out, cap, "%s", sd->display_name[0] ? sd->display_name : sd->name);
    } else if (ty->kind == SW_T_ENUM) {
        snprintf(out, cap, "%s", p->enums[ty->ref].name);
    } else if (ty->kind == SW_T_CLASS) {
        snprintf(out, cap, "%s", p->classes[ty->ref].name);
    } else if (ty->kind == SW_T_PROTOCOL) {
        snprintf(out, cap, "%s", p->protocols[ty->ref].name);
    } else if (ty->kind == SW_T_ACTOR) {
        snprintf(out, cap, "%s", p->actors[ty->ref].name);
    } else {
        snprintf(out, cap, "T");
    }
}



void sw_store_lazy(SwiftParser *p, SwVar *v, SwVal value, int line) {
    if (v->type < 0) v->type = value.type;
    if (v->type < 0 || sw_managed_type(p, v->type)) sw_die(line, "lazy local requires an unmanaged result");
    if (!v->n) {
        v->n = sw_type_nvals(p, v->type);
        if (v->n > SW_MAX_WIRES) sw_die(line, "lazy value too wide");
        for (int j = 0; j < v->n; j++) v->slots[j] = sw_new_slot(p->core);
    }
    sw_write_var(p, v, value);
    sw_write_slot(v->lazy_ready, sw_const(1));
}

static void sw_force_lazy(SwiftParser *p, SwVar *v) {
    int site = v->lazy_site - 1;
    SwSave body = p->lazy[site].body;
    if (p->core != p->lazy[site].core || v->expanding) sw_die(body.line, "invalid lazy capture");
    uint32_t done = cf_new_label(body.line);
    sw_node(OP_BRNZ, 0, 0, sw_read_slot(v->lazy_ready), WIRE_NONE, WIRE_NONE, done);
    SwLexer resume = p->lex;
    p->lex.pos = body.pos;
    p->lex.line = body.line;
    p->lex.t = body.t;
    unsigned first = p->lazy[site].scope, count = p->var_count;
    char hidden[SW_MAX_VARS];
    for (unsigned j = first; j < count; j++) {
        hidden[j] = p->vars[j].name[0];
        p->vars[j].name[0] = 0;
    }
    v->expanding = 1;
    SwVal value = sw_typed_expr(p, v->type);
    v->expanding = 0;
    for (unsigned j = first; j < count; j++) p->vars[j].name[0] = hidden[j];
    p->lex = resume;
    sw_store_lazy(p, v, value, body.line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
}

SwVal sw_read_var(SwiftParser *p, SwVar *v) {
    if (v->lazy_site) sw_force_lazy(p, v);
    if (v->deferred == SW_LOCAL_EMPTY || v->deferred == SW_LOCAL_MAYBE)
        sw_die(p->lex.t.line, "constant '%s' used before initialization", v->name);
    SwVal r;
    memset(&r, 0, sizeof(r));
    r.type = v->type;
    r.n = v->n;
    for (int i = 0; i < v->n; i++) r.w[i] = sw_read_slot(v->slots[i]);
    r.lv_var = v;
    r.lv_off = 0;
    return r;
}



void sw_write_var(SwiftParser *p, SwVar *v, SwVal value) {
    value = sw_convert(p, value, v->type, p->lex.t.line);
    for (int i = 0; i < v->n; i++)
        sw_write_slot(v->slots[i], i < value.n ? value.w[i] : sw_const(0));
}



SwVal sw_struct_field(SwiftParser *p, SwVal v, int fi) {
    SwStruct *sd = &p->structs[p->types[v.type].ref];
    int type = sd->fields[fi].type, offset = sd->field_off[fi];
    SwVal out = {.type = type, .n = sw_type_nvals(p, type)};
    if (sd->did_set[fi] && !(p->core == &g_cf.cores[sd->did_set[fi]] &&
                             v.lv_var && !strcmp(v.lv_var->name, "self"))) {
        out.observer_owner = v.type;
        out.observer_field = fi;
    }
    for (int j = 0; j < out.n; j++) out.w[j] = v.w[offset + j];
    if (sd->fields[fi].is_weak) out = sw_promote_weak_field(p, type, out.w[1], p->lex.t.line);
    if (!sw_struct_setter_visible(p, sd, fi, p->lex.t.line)) return out;
    if (v.lv_var) {
        out.lv_var = v.lv_var;
        out.lv_off = v.lv_off + offset;
    }
    if (v.lv_mem) {
        out.lv_mem = 1;
        out.lv_base = v.lv_base;
        out.lv_byte_off = v.lv_byte_off + offset * 8;
    }
    return out;
}

int sw_lv_valid(SwVal v) {
    return v.lv_mem || v.lv_var != NULL;
}



/* S10a/S10b/S12: a local variable's own String/array storage can be mutated
 * in place; a field (or an optional payload inside a local) gets a private
 * copy so sibling copies keep their old arena block. */
int sw_lv_direct_local(SwiftParser *p, SwVal v) {
    (void)p;
    return !v.lv_mem && v.lv_var && v.lv_off == 0 &&
           v.lv_var->type == v.type;
}



void sw_lv_store_wires(SwiftParser *p, SwVal lv, SwVal value, int line) {
    (void)p;
    if (!sw_lv_valid(lv))
        sw_die(line, "assignment target is not an lvalue");
    if (value.n != lv.n)
        sw_die(line, "assigned value has the wrong shape");
    if (lv.observer_owner) {
        SwStruct *sd = &p->structs[p->types[lv.observer_owner].ref];
        int fi = lv.observer_field, off = sd->field_off[fi], n = sd->total_nvals;
        if ((sw_value_arg_count(n)) + lv.n > MAX_CALL_ARGS) sw_die(line, "too many arguments for didSet");
        uint16_t args[MAX_CALL_ARGS];
        SwVal owner = {.type = sd->type_id, .n = n, .lv_var = lv.lv_var,
                       .lv_off = lv.lv_off - off, .lv_mem = lv.lv_mem,
                       .lv_base = lv.lv_base, .lv_byte_off = lv.lv_byte_off - 8 * off};
        for (int i = 0; i < n; i++) {
            if (i >= off && i < off + lv.n) owner.w[i] = value.w[i - off];
            else if (owner.lv_mem)
                owner.w[i] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), owner.lv_base,
                                  WIRE_NONE, WIRE_NONE, owner.lv_byte_off + i * 8);
            else owner.w[i] = sw_read_slot(owner.lv_var->slots[owner.lv_off + i]);
        }
        int count = sw_value_args(p, &owner, args, line);
        for (int i = 0; i < lv.n; i++) args[count + i] = lv.w[i];
        uint16_t buf = sw_call_raw(p, sd->did_set[fi], args, count + lv.n, line);
        SwVal updated = {.type = owner.type, .n = n};
        for (int i = 0; i < n; i++)
            updated.w[i] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), buf, WIRE_NONE, WIRE_NONE, 8 * i);
        sw_lv_store_wires(p, owner, updated, line);
        return;
    }
    sw_store_binding(p, lv, value, line);
}



/* Store through an lvalue, giving String/array/optional-aggregate fields
 * fresh immutable field-arena storage for value semantics. */
void sw_lv_store_value(SwiftParser *p, SwVal lv, SwVal value, int line) {
    if (!sw_lv_valid(lv))
        sw_die(line, "assignment target is not an lvalue");
    value = sw_convert(p, value, lv.type, line);
    if (value.n != lv.n)
        sw_die(line, "assigned value has the wrong shape");
    /* Actor state can point at a literal or an outstanding reply. Replace
     * the pair with a fresh snapshot instead of mutating its storage. */
    if (sw_lv_direct_local(p, lv) && !lv.lv_var->actor_field && sw_is_string(p, lv.type)) {
        sw_string_store(p, lv.lv_var, value, line);
        return;
    }
    if (sw_lv_direct_local(p, lv) && sw_is_array(p, lv.type)) {
        sw_array_store(p, lv.lv_var, value, line);
        return;
    }
    if (sw_is_string(p, lv.type) || sw_is_array(p, lv.type) ||
        sw_optional_aggregate_leaf(p, lv.type) >= 0)
        value = sw_copy_aggregate_field(p, value, lv.type, line);
    sw_lv_store_wires(p, lv, value, line);
}



SwVar *sw_find_var(SwiftParser *p, const char *name) {
    for (unsigned i = p->var_count; i > 0; i--)
        if (!p->vars[i - 1].local_type && strcmp(p->vars[i - 1].name, name) == 0) return &p->vars[i - 1];
    return NULL;
}



SwVar *sw_var(SwiftParser *p, const char *name, int line) {
    SwVar *v = sw_find_var(p, name);
    if (!v) sw_die(line, "unknown variable '%s'", name);
    return v;
}



SwFunc *sw_func(SwiftParser *p, const char *name) {
    for (unsigned i = 0; i < p->func_count; i++)
        if (strcmp(p->funcs[i].name, name) == 0) return &p->funcs[i];
    return NULL;
}



SwStruct *sw_struct_find(SwiftParser *p, const char *name) {
    for (int i = 0; i < p->struct_count; i++)
        if (!strcmp(p->structs[i].name, name)) return &p->structs[i];
    return NULL;
}



SwEnum *sw_enum_find(SwiftParser *p, const char *name) {
    for (int i = 0; i < p->enum_count; i++)
        if (!strcmp(p->enums[i].name, name) &&
            (!p->enums[i].internal_module || p->enums[i].internal_module == sw_source_owner(p->lex.t.line)))
            return &p->enums[i];
    return NULL;
}



SwClass *sw_class_find(SwiftParser *p, const char *name) {
    for (int i = 0; i < p->class_count; i++)
        if (!strcmp(p->classes[i].name, name)) return &p->classes[i];
    return NULL;
}



int sw_class_field_index(SwClass *cd, const char *name) {
    for (int i = 0; i < cd->nfields; i++)
        if (!strcmp(cd->fields[i].name, name)) return i;
    return -1;
}



int sw_class_member_index(SwClass *cd, const char *name, int getter) {
    for (int i = 0; i < cd->nmethods; i++) {
        SwFunc *m = &cd->methods[i];
        if (!m->unavailable && m->is_getter == getter && !strcmp(m->name, name)) return i;
    }
    return -1;
}

int sw_class_method_index(SwClass *cd, const char *name) {
    int index = sw_class_member_index(cd, name, 1);
    return index >= 0 ? index : sw_class_member_index(cd, name, 0);
}



SwActor *sw_actor_find(SwiftParser *p, const char *name) {
    for (int i = 0; i < p->actor_count; i++)
        if (!strcmp(p->actors[i].name, name)) return &p->actors[i];
    return NULL;
}



int sw_actor_field_index(SwActor *ac, const char *name) {
    for (int i = 0; i < ac->nfields; i++)
        if (!strcmp(ac->fields[i].name, name)) return i;
    return -1;
}



int sw_actor_method_index(SwActor *ac, const char *name) {
    for (int i = 0; i < ac->nmethods; i++)
        if (!strcmp(ac->methods[i].name, name)) return i;
    return -1;
}



int sw_actor_total_instances(SwiftParser *p) {
    int total = 0;
    for (int i = 0; i < p->actor_count; i++) total += p->actors[i].ninstances;
    return total;
}



SwActorInstance *sw_actor_first_instance(SwiftParser *p) {
    for (int i = 0; i < p->actor_count; i++)
        if (p->actors[i].ninstances > 0) return &p->actors[i].inst[0];
    return NULL;
}



SwProtocol *sw_protocol_find(SwiftParser *p, const char *name) {
    for (int i = 0; i < p->protocol_count; i++)
        if (!strcmp(p->protocols[i].name, name)) return &p->protocols[i];
    return NULL;
}



int sw_protocol_method_index(SwProtocol *pr, const char *name) {
    for (int i = 0; i < pr->nmethods; i++)
        if (!strcmp(pr->methods[i].name, name)) return i;
    return -1;
}



int sw_protocol_prop_index(SwProtocol *pr, const char *name) {
    for (int i = 0; i < pr->nprops; i++)
        if (!strcmp(pr->props[i].name, name)) return i;
    return -1;
}



int sw_struct_member_index(SwStruct *sd, const char *name, int getter) {
    for (int i = 0; i < sd->nmethods; i++)
        if (sd->methods[i].is_getter == getter && !strcmp(sd->methods[i].name, name)) return i;
    return -1;
}

int sw_struct_method_index(SwStruct *sd, const char *name) {
    for (int i = 0; i < sd->nmethods; i++)
        if (!strcmp(sd->methods[i].name, name)) return i;
    return -1;
}



int sw_enum_method_index(SwEnum *en, const char *name) {
    for (int i = 0; i < en->nmethods; i++)
        if (!strcmp(en->methods[i].name, name)) return i;
    return -1;
}



int sw_type_tag(SwiftParser *p, int type) {
    if (type < 0) return 0;
    SwType *t = &p->types[type];
    if (t->kind == SW_T_CLASS) return SW_TAG_CLASS_BASE + t->ref;
    if (t->kind == SW_T_STRUCT) return SW_TAG_STRUCT_BASE + t->ref;
    if (t->kind == SW_T_ENUM) return SW_TAG_ENUM_BASE + t->ref;
    /* Builtins inhabit a separate tag range from nominal witnesses and nil. */
    return SW_TAG_ENUM_BASE + SW_MAX_ENUMS + type;
}

