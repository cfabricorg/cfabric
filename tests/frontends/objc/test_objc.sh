#!/bin/sh
set -eu
[ "$(uname)" = Darwin ] || exit 0
cf=${CFABRIC:-./cfabric}
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
cat > "$dir/main.swift" <<'SWIFT'
@_extern(c) func countChars(_ n: Int) -> Int
print(countChars(12345))
SWIFT
cat > "$dir/bridge.m" <<'OBJC'
#import <Foundation/Foundation.h>
extern long offset(void);
long countChars(long n) {
    @autoreleasepool {
        return [[NSString stringWithFormat:@"%ld", n] length] + offset();
    }
}
OBJC
echo 'long offset(void) { return 7; }' > "$dir/offset.c"
"$cf" -o "$dir/app" "$dir/main.swift" "$dir/bridge.m" "$dir/offset.c"
[ "$("$dir/app")" = 12 ]
"$cf" -c "$dir/bridge.m" -o "$dir/bridge.o"
"$cf" -o "$dir/app" "$dir/main.swift" "$dir/bridge.o" "$dir/offset.c" -framework Foundation -lobjc
[ "$("$dir/app")" = 12 ]
cat > "$dir/main.m" <<'OBJC'
#import <Foundation/Foundation.h>
int main(void) {
    @autoreleasepool { return [@"Hello" length] != EXPECTED; }
}
OBJC
"$cf" -DEXPECTED=5 "$dir/main.m"
"$cf" --lang=objc -DEXPECTED=5 --emit-only "$dir/main.m"
echo 'disp(42);' > "$dir/script.m"
[ "$("$cf" "$dir/script.m")" = 42 ]
[ "$("$cf" --lang=matlab "$dir/script.m")" = 42 ]
