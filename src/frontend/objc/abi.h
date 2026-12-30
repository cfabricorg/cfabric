#ifndef CF_OBJC_ABI_H
#define CF_OBJC_ABI_H

#include "cfabric_ir.h"

/* Apple LP64 runtime. A selector has a fixed signature in this small
 * Foundation subset. Never infer the ABI from the caller's expressions. */
typedef struct {
    const char *selector;
    const char *class_name; /* NULL for an instance method */
    char result;
    const char *arguments;
    bool variadic;
} CfObjcMethod;

static inline const CfObjcMethod *cf_objc_method(const char *selector, const char *cls) {
    static const CfObjcMethod methods[] = {
        {"mainBundle", "NSBundle", '@', "", false},
        {"objectForInfoDictionaryKey:", NULL, '@', "@", false},
        {"resourceURL", NULL, '@', "", false},
        {"colorWithSRGBRed:green:blue:alpha:", "NSColor", '@', "dddd", false},
        {"colorWithWhite:alpha:", "NSColor", '@', "dd", false},
        {"redComponent", NULL, 'd', "", false},
        {"greenComponent", NULL, 'd', "", false},
        {"blueComponent", NULL, 'd', "", false},
        {"alphaComponent", NULL, 'd', "", false},
        {"begin", "CATransaction", 'v', "", false},
        {"commit", "CATransaction", 'v', "", false},
        {"flush", "CATransaction", 'v', "", false},
        {"setAnimationDuration:", "CATransaction", 'v', "d", false},
        {"animationDuration", "CATransaction", 'd', "", false},
        {"systemFontOfSize:", "NSFont", '@', "d", false},
        {"pointSize", NULL, 'd', "", false},
        {"fontName", NULL, '@', "", false},
        {"sharedApplication", "NSApplication", '@', "", false},
        {"isActive", NULL, 'B', "", false},
        {"setActivationPolicy:", NULL, 'B', "q", false},
        {"activateIgnoringOtherApps:", NULL, 'v', "B", false},
        {"run", NULL, 'v', "", false},
        {"typeWithIdentifier:", "UTType", '@', "@", false},
        {"typeWithMIMEType:", "UTType", '@', "@", false},
        {"preferredMIMEType", NULL, '@', "", false},
        {"isAbsolutePath", NULL, 'B', "", false},
        {"stringByExpandingTildeInPath", NULL, '@', "", false},
        {"stringByStandardizingPath", NULL, '@', "", false},
        {"URLByResolvingSymlinksInPath", NULL, '@', "", false},
        {"URLByStandardizingPath", NULL, '@', "", false},
        {"path", NULL, '@', "", false},
        {"fileURLWithPath:", "NSURL", '@', "@", false},
        {"addObject:", NULL, 'v', "@", false},
        {"setExecutableURL:", NULL, 'v', "@", false},
        {"setStandardInput:", NULL, 'v', "@", false},
        {"setStandardOutput:", NULL, 'v', "@", false},
        {"setStandardError:", NULL, 'v', "@", false},
        {"initWithFileDescriptor:closeOnDealloc:", NULL, '@', "iB", false},
        {"fileHandleForReading", NULL, '@', "", false},
        {"fileHandleForWriting", NULL, '@', "", false},
        {"availableData", NULL, '@', "", false},
        {"bytes", NULL, '*', "", false},
        {"dataWithJSONObject:options:error:", "NSJSONSerialization", '@', "@Q@", false},
        {"isValidJSONObject:", "NSJSONSerialization", 'B', "@", false},
        {"numberWithBool:", "NSNumber", '@', "B", false},
        {"array", "NSMutableArray", '@', "", false},
        {"dictionary", "NSMutableDictionary", '@', "", false},
        {"null", "NSNull", '@', "", false},
        {"JSONObjectWithData:options:error:", "NSJSONSerialization", '@', "@Q@", false},
        {"isKindOfClass:", NULL, 'B', "@", false},
        {"objCType", NULL, '*', "", false},
        {"boolValue", NULL, 'B', "", false},
        {"stringValue", NULL, '@', "", false},
        {"URLProtocol:didLoadData:", NULL, 'v', "@@", false},
        {"URLProtocol:didReceiveResponse:cacheStoragePolicy:", NULL, 'v', "@@Q", false},
        {"URLProtocol:didFailWithError:", NULL, 'v', "@@", false},
        {"URLProtocolDidFinishLoading:", NULL, 'v', "@", false},
        {"dataWithBytes:length:", "NSData", '@', "*Q", false},
        {"writeData:error:", NULL, 'B', "@@", false},
        {"closeAndReturnError:", NULL, 'B', "@", false},
        {"setArguments:", NULL, 'v', "@", false},
        {"launchAndReturnError:", NULL, 'B', "@", false},
        {"waitUntilExit", NULL, 'v', "", false},
        {"terminate", NULL, 'v', "", false},
        {"isRunning", NULL, 'B', "", false},
        {"terminationStatus", NULL, 'i', "", false},
        {"processIdentifier", NULL, 'i', "", false},
        {"initWithURL:statusCode:HTTPVersion:headerFields:", NULL, '@', "@q@@", false},
        {"dataForKey:", NULL, '@', "@", false},
        {"removeObjectForKey:", NULL, 'v', "@", false},
        {"dictionaryForKey:", NULL, '@', "@", false},
        {"setBool:forKey:", NULL, 'v', "B@", false},
        {"setInteger:forKey:", NULL, 'v', "q@", false},
        {"setDouble:forKey:", NULL, 'v', "d@", false},
        {"setObject:forKey:", NULL, 'v', "@@", false},
        {"valueForHTTPHeaderField:", NULL, '@', "@", false},
        {"initWithDomain:code:userInfo:", NULL, '@', "@q@", false},
        {"domain", NULL, '@', "", false},
        {"isEqualToString:", NULL, 'B', "@", false},
        {"code", NULL, 'q', "", false},
        {"localizedDescription", NULL, '@', "", false},
        {"statusCode", NULL, 'q', "", false},
        {"dataTaskWithURL:", NULL, '@', "@", false},
        {"taskIdentifier", NULL, 'Q', "", false},
        {"cancel", NULL, 'v', "", false},
        {"resume", NULL, 'v', "", false},
        {"suspend", NULL, 'v', "", false},
        {"sharedSession", "NSURLSession", '@', "", false},
        {"currentLocale", "NSLocale", '@', "", false},
        {"localeIdentifier", NULL, '@', "", false},
        {"standardUserDefaults", "NSUserDefaults", '@', "", false},
        {"escapedPatternForString:", "NSRegularExpression", '@', "@", false},
        /* NSRange is two consecutive NSUInteger arguments on Darwin LP64. */
        {"firstMatchInString:options:range:", NULL, '@', "@QQQ", false},
        {"numberOfMatchesInString:options:range:", NULL, 'Q', "@QQQ", false},
        {"initWithPattern:options:error:", NULL, '@', "@Q*", false},
        {"pattern", NULL, '@', "", false},
        {"numberOfCaptureGroups", NULL, 'Q', "", false},
        {"rangeOfUnit:startDate:interval:forDate:", NULL, 'B', "Q@@@", false},
        {"component:fromDate:", NULL, 'q', "Q@", false},
        {"dateByAddingUnit:value:toDate:options:", NULL, '@', "Qq@Q", false},
        {"timeIntervalSinceReferenceDate", NULL, 'd', "", false},
        {"timeZone", NULL, '@', "", false},
        {"setTimeZone:", NULL, 'v', "@", false},
        {"setLocale:", NULL, 'v', "@", false},
        {"initWithLocaleIdentifier:", NULL, '@', "@", false},
        {"formatOptions", NULL, 'Q', "", false},
        {"setFormatOptions:", NULL, 'v', "Q", false},
        {"dateFromString:", NULL, '@', "@", false},
        {"setCalendar:", NULL, 'v', "@", false},
        {"setDateFormat:", NULL, 'v', "@", false},
        {"localizedStringFromDate:dateStyle:timeStyle:", "NSDateFormatter", '@', "@QQ", false},
        {"stringFromDate:", NULL, '@', "@", false},
        {"setYear:", NULL, 'v', "q", false},
        {"setMonth:", NULL, 'v', "q", false},
        {"setDay:", NULL, 'v', "q", false},
        {"setHour:", NULL, 'v', "q", false},
        {"setMinute:", NULL, 'v', "q", false},
        {"setSecond:", NULL, 'v', "q", false},
        {"isValidDateInCalendar:", NULL, 'B', "@", false},
        {"currentCalendar", "NSCalendar", '@', "", false},
        {"dateWithTimeIntervalSinceReferenceDate:", "NSDate", '@', "d", false},
        {"isDate:inSameDayAsDate:", NULL, 'B', "@@", false},
        {"defaultManager", "NSFileManager", '@', "", false},
        {"stringWithContentsOfURL:encoding:error:", "NSString", '@', "@Q@", false},
        {"dataWithContentsOfURL:options:error:", "NSData", '@', "@Q@", false},
        {"writeToURL:options:error:", NULL, 'B', "@Q@", false},
        {"temporaryDirectory", NULL, '@', "", false},
        {"createDirectoryAtURL:withIntermediateDirectories:attributes:error:", NULL, 'B', "@B@@", false},
        {"destinationOfSymbolicLinkAtPath:error:", NULL, '@', "@@", false},
        {"contentsOfDirectoryAtURL:includingPropertiesForKeys:options:error:", NULL, '@', "@@Q@", false},
        {"hasDirectoryPath", NULL, 'B', "", false},
        {"contentsOfDirectoryAtPath:error:", NULL, '@', "@@", false},
        {"attributesOfItemAtPath:error:", NULL, '@', "@@", false},
        {"fileModificationDate", NULL, '@', "", false},
        {"removeItemAtURL:error:", NULL, 'B', "@@", false},
        {"moveItemAtURL:toURL:error:", NULL, 'B', "@@@", false},
        {"copyItemAtURL:toURL:error:", NULL, 'B', "@@@", false},
        {"fileExistsAtPath:isDirectory:", NULL, 'B', "@*", false},
        {"fileExistsAtPath:", NULL, 'B', "@", false},
        {"currentDirectoryPath", NULL, '@', "", false},
        {"processInfo", "NSProcessInfo", '@', "", false},
        {"arguments", NULL, '@', "", false},
        {"environment", NULL, '@', "", false},
        {"allKeys", NULL, '@', "", false},
        {"objectForKey:", NULL, '@', "@", false},
        {"boolForKey:", NULL, 'B', "@", false},
        {"bundleWithPath:", "NSBundle", '@', "@", false},
        {"load", NULL, 'B', "", false},
        {"requestAuthorizationWithOptions:completionHandler:", NULL, 'v', "Q@", false},
        {"removePendingNotificationRequestsWithIdentifiers:", NULL, 'v', "@", false},
        {"removeDeliveredNotificationsWithIdentifiers:", NULL, 'v', "@", false},
        {"setTitle:", NULL, 'v', "@", false},
        {"setThreadIdentifier:", NULL, 'v', "@", false},
        {"setUserInfo:", NULL, 'v', "@", false},
        {"setSound:", NULL, 'v', "@", false},
        {"defaultSound", "UNNotificationSound", '@', "", false},
        {"initWithCalendarIdentifier:", NULL, '@', "@", false},
        {"timeZoneForSecondsFromGMT:", "NSTimeZone", '@', "q", false},
        {"components:fromDate:", NULL, '@', "Q@", false},
        {"triggerWithDateMatchingComponents:repeats:", "UNCalendarNotificationTrigger", '@', "@B", false},
        {"requestWithIdentifier:content:trigger:", "UNNotificationRequest", '@', "@@@", false},
        {"addNotificationRequest:withCompletionHandler:", NULL, 'v', "@@", false},
        {"URLByDeletingPathExtension", NULL, '@', "", false},
        {"stringByDeletingPathExtension", NULL, '@', "", false},
        {"stringByDeletingLastPathComponent", NULL, '@', "", false},
        {"pathExtension", NULL, '@', "", false},
        {"URLByAppendingPathExtension:", NULL, '@', "@", false},
        {"alphanumericCharacterSet", "NSCharacterSet", '@', "", false},
        {"URLWithString:relativeToURL:", "NSURL", '@', "@@", false},
        {"absoluteURL", NULL, '@', "", false},
        {"setURL:", NULL, 'v', "@", false},
        {"URLWithString:", "NSURL", '@', "@", false},
        {"fileURLWithPath:isDirectory:", "NSURL", '@', "@B", false},
        {"absoluteString", NULL, '@', "", false},
        {"scheme", NULL, '@', "", false},
        {"host", NULL, '@', "", false},
        {"lastPathComponent", NULL, '@', "", false},
        {"isFileURL", NULL, 'B', "", false},
        {"URLByDeletingLastPathComponent", NULL, '@', "", false},
        {"URLByAppendingPathComponent:isDirectory:", NULL, '@', "@B", false},
        {"URLByAppendingPathComponent:", NULL, '@', "@", false},
        {"createFileAtPath:contents:attributes:", NULL, 'B', "@@@", false},
        {"dictionaryWithObject:forKey:", "NSDictionary", '@', "@@", false},
        {"substringWithRange:", NULL, '@', "QQ", false},
        {"matchesInString:options:range:", NULL, '@', "@QQQ", false},
        {"numberOfRanges", NULL, 'Q', "", false},
        {"methodSignatureForSelector:", NULL, '@', "@", false},
        {"invocationWithMethodSignature:", "NSInvocation", '@', "@", false},
        {"setSelector:", NULL, 'v', "@", false},
        {"setArgument:atIndex:", NULL, 'v', "*q", false},
        {"invokeWithTarget:", NULL, 'v', "@", false},
        {"getReturnValue:", NULL, 'v', "*", false},
        {"initWithString:", NULL, '@', "@", false},
        {"replaceCharactersInRange:withString:", NULL, 'v', "QQ@", false},
        {"alloc", "NSMutableString", '@', "", false},
        {"alloc", "NSURLComponents", '@', "", false},
        {"initWithURL:resolvingAgainstBaseURL:", NULL, '@', "@B", false},
        {"percentEncodedPath", NULL, '@', "", false},
        {"percentEncodedQuery", NULL, '@', "", false},
        {"URL", NULL, '@', "", false},
        {"setScheme:", NULL, 'v', "@", false},
        {"setHost:", NULL, 'v', "@", false},
        {"setPort:", NULL, 'v', "@", false},
        {"setPath:", NULL, 'v', "@", false},
        {"setUser:", NULL, 'v', "@", false},
        {"setPassword:", NULL, 'v', "@", false},
        {"setQuery:", NULL, 'v', "@", false},
        {"setFragment:", NULL, 'v', "@", false},
        {"port", NULL, '@', "", false},
        {"user", NULL, '@', "", false},
        {"password", NULL, '@', "", false},
        {"query", NULL, '@', "", false},
        {"fragment", NULL, '@', "", false},
        {"string", NULL, '@', "", false},
        {"enumeratorAtURL:includingPropertiesForKeys:options:errorHandler:", NULL, '@', "@@Q@", false},
        {"nextObject", NULL, '@', "", false},
        {"skipDescendants", NULL, 'v', "", false},
        {"replaceItemAtURL:withItemAtURL:backupItemName:options:resultingItemURL:error:", NULL, 'B', "@@@Q@@", false},
        {"delegate", NULL, '@', "", false},
        {"configuration", NULL, '@', "", false},
        {"defaultSessionConfiguration", "NSURLSessionConfiguration", '@', "", false},
        {"ephemeralSessionConfiguration", "NSURLSessionConfiguration", '@', "", false},
        {"sessionWithConfiguration:delegate:delegateQueue:", "NSURLSession", '@', "@@@", false},
        {"invalidateAndCancel", NULL, 'v', "", false},
        {"finishTasksAndInvalidate", NULL, 'v', "", false},
        {"setDelegate:", NULL, 'v', "@", false},
        {"state", NULL, 'q', "", false},
        {"fileURLWithPath:isDirectory:relativeToURL:", "NSURL", '@', "@B@", false},
        {"fileURLWithPath:relativeToURL:", "NSURL", '@', "@@", false},
        {"isExecutableFileAtPath:", NULL, 'B', "@", false},
        {"isReadableFileAtPath:", NULL, 'B', "@", false},
        {"isWritableFileAtPath:", NULL, 'B', "@", false},
        {"isDeletableFileAtPath:", NULL, 'B', "@", false},
        {"setTimeoutIntervalForRequest:", NULL, 'v', "d", false},
        {"setTimeoutIntervalForResource:", NULL, 'v', "d", false},
        {"timeoutIntervalForRequest", NULL, 'd', "", false},
        {"timeoutIntervalForResource", NULL, 'd', "", false},
        {"setRequestCachePolicy:", NULL, 'v', "Q", false},
        {"setHTTPShouldSetCookies:", NULL, 'v', "B", false},
        {"HTTPShouldSetCookies", NULL, 'B', "", false},
        {"setURLCredentialStorage:", NULL, 'v', "@", false},
        {"setURLCache:", NULL, 'v', "@", false},
        {"setHTTPCookieStorage:", NULL, 'v', "@", false},
        {"setConnectionProxyDictionary:", NULL, 'v', "@", false},
        {"initWithURL:", NULL, '@', "@", false},
        {"setHTTPMethod:", NULL, 'v', "@", false},
        {"HTTPBodyStream", NULL, '@', "", false},
        {"setHTTPBodyStream:", NULL, 'v', "@", false},
        {"inputStreamWithData:", "NSInputStream", '@', "@", false},
        {"open", NULL, 'v', "", false},
        {"close", NULL, 'v', "", false},
        {"read:maxLength:", NULL, 'q', "*Q", false},
        {"streamError", NULL, '@', "", false},
        {"hasBytesAvailable", NULL, 'B', "", false},
        {"setHTTPBody:", NULL, 'v', "@", false},
        {"allHTTPHeaderFields", NULL, '@', "", false},
        {"HTTPMethod", NULL, '@', "", false},
        {"HTTPBody", NULL, '@', "", false},
        {"setProtocolClasses:", NULL, 'v', "@", false},
        {"setTimeoutInterval:", NULL, 'v', "d", false},
        {"timeoutInterval", NULL, 'd', "", false},
        {"dataTaskWithRequest:", NULL, '@', "@", false},
        {"mutableCopy", NULL, '@', "", false},
        {"setValue:forHTTPHeaderField:", NULL, 'v', "@@", false},
        {"addValue:forHTTPHeaderField:", NULL, 'v', "@@", false},
        {"initWithURL:MIMEType:expectedContentLength:textEncodingName:", NULL, '@', "@@q@", false},
        {"MIMEType", NULL, '@', "", false},
        {"expectedContentLength", NULL, 'q', "", false},
        {"textEncodingName", NULL, '@', "", false},
        {"dataTaskWithRequest:completionHandler:", NULL, '@', "@@", false},
        {"setEnvironment:", NULL, 'v', "@", false},
        {"setCurrentDirectoryURL:", NULL, 'v', "@", false},
        {"resourceValuesForKeys:error:", NULL, '@', "@@", false},
        {"setAttributes:ofItemAtPath:error:", NULL, 'B', "@@@", false},
        {"initWithBase64EncodedString:options:", NULL, '@', "@Q", false},
        {"fileHandleWithStandardInput", "NSFileHandle", '@', "", false},
        {"fileHandleWithStandardOutput", "NSFileHandle", '@', "", false},
        {"fileHandleWithStandardError", "NSFileHandle", '@', "", false},
        {"fileHandleWithNullDevice", "NSFileHandle", '@', "", false},
        {"fileHandleForReadingFromURL:error:", "NSFileHandle", '@', "@@", false},
        {"fileHandleForWritingToURL:error:", "NSFileHandle", '@', "@@", false},
        {"readDataUpToLength:error:", NULL, '@', "Q@", false},
        {"seekToEndReturningOffset:error:", NULL, 'B', "@@", false},
        {"writeData:", NULL, 'v', "@", false},
        {"currentDirectoryURL", NULL, '@', "", false},
        {"executableURL", NULL, '@', "", false},
        {"stringByReplacingOccurrencesOfString:withString:options:range:", NULL, '@', "@@QQQ", false},
        {"setReadabilityHandler:", NULL, 'v', "@", false},
        {"setNumberStyle:", NULL, 'v', "Q", false},
        {"setUsesGroupingSeparator:", NULL, 'v', "B", false},
        {"stringFromNumber:", NULL, '@', "@", false},
        {"getPendingNotificationRequestsWithCompletionHandler:", NULL, 'v', "@", false},
        {"getDeliveredNotificationsWithCompletionHandler:", NULL, 'v', "@", false},
        {"client", NULL, '@', "", false},
        {"request", NULL, '@', "", false},
        {"identifier", NULL, '@', "", false},
        {"content", NULL, '@', "", false},
        {"title", NULL, '@', "", false},
        {"userInfo", NULL, '@', "", false},
        {"getNotificationSettingsWithCompletionHandler:", NULL, 'v', "@", false},
        {"authorizationStatus", NULL, 'q', "", false},
        {"currentNotificationCenter", "UNUserNotificationCenter", '@', "", false},
        {"supportsContentExtensions", NULL, 'B', "", false},
        {"arrayWithObjects:count:", "NSArray", '@', "@Q", false},
        {"count", NULL, 'Q', "", false},
        {"objectAtIndex:", NULL, '@', "Q", false},
        {"stringWithFormat:", "NSString", '@', "@", true},
        {"alloc", "NSObject", '@', "", false},
        {"new", "NSRecursiveLock", '@', "", false},
        {"lock", NULL, 'v', "", false},
        {"unlock", NULL, 'v', "", false},
        {"tryLock", NULL, 'B', "", false},
        {"new", "NSObject", '@', "", false},
        {"class", "NSObject", '@', "", false},
        {"conformsToProtocol:", NULL, 'B', "@", false},
        {"isEqual:", NULL, 'B', "@", false},
        {"hash", NULL, 'Q', "", false},
        {"init", NULL, '@', "", false},
        {"class", NULL, '@', "", false},
        {"alloc", "NSString", '@', "", false},
        {"initWithBytes:length:encoding:", NULL, '@', "*QQ", false},
        {"stringWithUTF8String:", "NSString", '@', "*", false},
        {"numberWithLong:", "NSNumber", '@', "q", false},
        {"numberWithDouble:", "NSNumber", '@', "d", false},
        {"length", NULL, 'Q', "", false},
        {"controlCharacterSet", "NSCharacterSet", '@', "", false},
        {"longCharacterIsMember:", NULL, 'B', "I", false},
        {"characterSetWithCharactersInString:", "NSCharacterSet", '@', "@", false},
        {"stringByTrimmingCharactersInSet:", NULL, '@', "@", false},
        {"substringToIndex:", NULL, '@', "Q", false},
        {"lengthOfBytesUsingEncoding:", NULL, 'Q', "Q", false},
        {"stringByReplacingOccurrencesOfString:withString:", NULL, '@', "@@", false},
        {"capitalizedString", NULL, '@', "", false},
        {"localizedCaseInsensitiveContainsString:", NULL, 'B', "@", false},
        {"stringByFoldingWithOptions:locale:", NULL, '@', "Q@", false},
        {"caseInsensitiveCompare:", NULL, 'q', "@", false},
        {"localizedCaseInsensitiveCompare:", NULL, 'q', "@", false},
        {"localizedStandardCompare:", NULL, 'q', "@", false},
        {"uppercaseString", NULL, '@', "", false},
        {"lowercaseString", NULL, '@', "", false},
        {"UTF8String", NULL, '*', "", false},
        {"stringByAppendingString:", NULL, '@', "@", false},
        {"substringFromIndex:", NULL, '@', "Q", false},
        {"longValue", NULL, 'q', "", false},
        {"doubleValue", NULL, 'd', "", false},
        {"description", NULL, '@', "", false},
        {"conformsToProtocol:", NULL, 'B', "@", false},
        {"performSelectorOnMainThread:withObject:waitUntilDone:", NULL, 'v', "@@B", false},
        {"respondsToSelector:", NULL, 'B', "@", false},
        {"copy", NULL, '@', "", false},
        {"retain", NULL, '@', "", false},
        {"release", NULL, 'v', "", false},
        {"autorelease", NULL, '@', "", false}
    };
    for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); i++) {
        const CfObjcMethod *m = &methods[i];
        if (strcmp(selector, m->selector)) continue;
        if (cls ? m->class_name && !strcmp(cls, m->class_name) : !m->class_name) return m;
    }
    return NULL;
}

static inline CType cf_objc_type(char code) {
    switch (code) {
    case '@': return (CType){.base = TY_VOID, .ptr_depth = 1};
    case '*': return (CType){.base = TY_I8, .ptr_depth = 1};
    case 'B': return (CType){.base = TY_U8};
    case 'i': return (CType){.base = TY_I32};
    case 'I': return (CType){.base = TY_U32};
    case 'f': return (CType){.base = TY_F32};
    case 'q': return (CType){.base = TY_I64};
    case 'Q': return (CType){.base = TY_U64};
    case 'd': return (CType){.base = TY_F64};
    case 'v': return (CType){.base = TY_VOID};
    default: cf_die(0, "unsupported Objective-C ABI type '%c'", code);
    }
    return (CType){0};
}

/* The same objc_msgSend symbol needs distinct IR prototypes, especially
 * when one call uses FP registers and another uses integer registers. */
static inline int cf_objc_prototype(const char *symbol, char result, const char *args, bool variadic) {
    CType ret = cf_objc_type(result);
    size_t n = strlen(args);
    for (unsigned i = 0; i < g_cf.extern_count; i++) {
        const ExternFn *e = &g_cf.externs[i];
        if (strcmp(e->name, symbol) || e->is_var || e->is_variadic != variadic || e->no_prototype ||
            e->num_params != n || e->ret_type.base != ret.base ||
            e->ret_type.ptr_depth != ret.ptr_depth) continue;
        size_t j = 0;
        for (; j < n; j++) {
            CType a = g_cf.param_types[e->param_offset + j], b = cf_objc_type(args[j]);
            if (a.base != b.base || a.ptr_depth != b.ptr_depth) break;
        }
        if (j == n) return (int)i;
    }
    if (g_cf.extern_count >= MAX_EXTERNS || n > MAX_CALL_ARGS ||
        strlen(symbol) >= sizeof(g_cf.externs[0].name)) cf_die(0, "Objective-C extern limit exceeded");
    int id = (int)g_cf.extern_count++;
    ExternFn *e = &g_cf.externs[id];
    memset(e, 0, sizeof(*e));
    cf_str_terminate(e->name, cf_str_cstr(symbol));
    e->is_variadic = variadic;
    e->ret_type = ret;
    e->num_params = (uint8_t)n;
    e->param_offset = cf_reserve_param_types((uint8_t)n);
    for (size_t i = 0; i < n; i++) g_cf.param_types[e->param_offset + i] = cf_objc_type(args[i]);
    return id;
}

static inline int cf_objc_extern(const char *symbol, char result, const char *args) {
    return cf_objc_prototype(symbol, result, args, false);
}

static inline int cf_objc_dispatch(const CfObjcMethod *method) {
    char args[MAX_CALL_ARGS + 1] = "@@"; /* self, _cmd */
    if (strlen(method->arguments) > MAX_CALL_ARGS - 2) cf_die(0, "too many Objective-C arguments");
    strcpy(args + 2, method->arguments);
    return cf_objc_prototype("objc_msgSend", method->result, args, method->variadic);
}
#endif
