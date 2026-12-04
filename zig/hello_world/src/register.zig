const user = @import("user.zig");

pub fn main() !void {
    // user 文件中的 User 一定要有 pub 修饰
    const u: user.User = undefined;
    _ = u;

    // user 文件中的 User.init 一定要有 pub 修饰
    const uu: user.User = user.User.init(1, "job", "mail");
    _ = uu;
}
