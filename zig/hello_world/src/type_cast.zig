const std = @import("std");
const expect = std.testing.expect;

test {
    const x: usize = 500;
    const y: u32 = @as(u32, x); // 明确的类型转换
    try expect(@TypeOf(y) == u32);
}

test {
    const x: usize = 500;
    const y: f32 = @floatFromInt(x); // 不是很明确，因为有小数部分
    try expect(@TypeOf(y) == f32);
}

test {
    const bytes align(@alignOf(u32)) = [_]u8{ 0x12, 0x12, 0x12, 0x12 };
    const u32_ptr: *const u32 = @ptrCast(&bytes); // 指针转换

    try expect(@TypeOf(u32_ptr) == *const u32);
}
