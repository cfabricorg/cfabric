const std = @import("std");

pub fn main() void {
    var acc: i64 = 0;
    var i: i64 = 1;
    while (i <= 10) : (i += 1) {
        acc += i * i;
    }
    std.debug.print("{d}\n", .{acc});
}
