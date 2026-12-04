const std = @import("std");

fn add(x: u8, y: u8) *const u8 {
    const result = x + y;
    return &result;
}

// every object (constant or not) whose length/size is known at compile time is stored in the stack space for the current scope.
// 确定的放到 stack 不确定动态的 放到 heap

// stack 比较小，作用域离开会后自动回收

pub fn main(init: std.process.Init) !void {
    var stdout_buffer: [1024]u8 = undefined;
    var stdout_writer = std.Io.File.stdout().writer(init.io, &stdout_buffer);
    const stdout = &stdout_writer.interface;

    // 编译会通过，但是 r 是 undefined
    const r = add(5, 12);
    _ = r;

    // 分配内存 可看到
    var safe: std.heap.SafeAllocator = .init(std.heap.page_allocator, .{});
    defer _ = safe.deinit();
    const allocator = safe.allocator();

    const name = "pedro";
    const output = try std.fmt.allocPrint(allocator, "hello {s}!!!", .{name});

    try stdout.print("{s}\n", .{output});
    try stdout.flush();
}

test {
    // 溢出 Segmentation fault (core dumped)
    var very_big_alloc: [1000 * 1000 * 24]u64 = undefined;
    @memset(very_big_alloc[0..], 0);
}
