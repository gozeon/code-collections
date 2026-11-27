const std = @import("std");

// 1. 映射 JSON 配置文件的结构体
const ServiceConfig = struct {
    name: []const u8 = "未命名服务",
    workDir: []const u8 = ".",
    command: []const u8 = "",
    autoStart: bool = false,
};

// 2. 内存中的服务实例（带安全自增数字 ID）
const ServiceItem = struct {
    id: usize,
    config: ServiceConfig,
};

// 3. 适配 Zig 0.17 std.Io 的按大小切割日志器
const RotatingLogger = struct {
    io: std.Io,
    log_path: []const u8,
    backup_path: []const u8,
    max_bytes: u64,
    file: std.Io.File,

    pub fn init(allocator: std.mem.Allocator, io: std.Io, service_id: usize, max_bytes: u64) !RotatingLogger {
        // Zig 0.17 新 API：创建多级目录
        try std.Io.Dir.cwd().createDirPath(io, "logs");

        // Zig 0.17 新 API：allocator.print 替代了旧的 std.fmt.allocPrint
        const log_path = try allocator.print("logs/svc_{d}.log", .{service_id});
        const backup_path = try allocator.print("logs/svc_{d}.log.old", .{service_id});

        const file = try openOrCreateFile(io, log_path);

        return RotatingLogger{
            .io = io,
            .log_path = log_path,
            .backup_path = backup_path,
            .max_bytes = max_bytes,
            .file = file,
        };
    }

    pub fn deinit(self: *RotatingLogger, allocator: std.mem.Allocator) void {
        self.file.close(self.io);
        allocator.free(self.log_path);
        allocator.free(self.backup_path);
    }

    fn openOrCreateFile(io: std.Io, path: []const u8) !std.Io.File {
        // 打开或创建文件，不清空已有内容
        return try std.Io.Dir.cwd().createFile(io, path, .{
            .read = true,
            .truncate = false,
        });
    }

    // 写入一行日志，并在写入前检查文件大小是否超过阈值
    pub fn writeLine(self: *RotatingLogger, msg: []const u8) !void {
        const stat = try self.file.stat(self.io);
        if (stat.size >= self.max_bytes) {
            try self.rotate();
        }

        // 获取当前文件末尾偏移量并追加写入
        const current_size = (try self.file.stat(self.io)).size;
        var write_buf: [1024]u8 = undefined;
        var file_writer = self.file.writer(self.io, &write_buf);
        try file_writer.seekTo(current_size);

        // Zig 0.17 新 API：获取当前时间戳（秒）
        const now_sec = std.Io.Clock.now(.real, self.io).toSeconds();
        try file_writer.interface.print("[{d}] {s}\n", .{ now_sec, msg });
        try file_writer.interface.flush(); // 0.17 的带缓冲 Writer 必须显式 flush
    }

    // 执行日志切割：关闭 -> 覆盖备份 -> 重建新文件
    fn rotate(self: *RotatingLogger) !void {
        self.file.close(self.io);
        const cwd = std.Io.Dir.cwd();
        cwd.deleteFile(self.io, self.backup_path) catch {};
        // Zig 0.17.1 签名：old_dir.rename(old_path, new_dir, new_path, io)
        try cwd.rename(self.log_path, cwd, self.backup_path, self.io);
        self.file = try openOrCreateFile(self.io, self.log_path);
    }
};

// 4. 启动子进程并实时捕获输出写入切割日志
fn runServiceAndLog(allocator: std.mem.Allocator, io: std.Io, svc: ServiceItem) !void {
    // 测试阈值设为 200 字节，方便直观看到日志切割效果
    var logger = try RotatingLogger.init(allocator, io, svc.id, 200);
    defer logger.deinit(allocator);

    try logger.writeLine("[Manager] 准备启动服务...");
    std.debug.print("==> 启动服务 [ID: {d}] {s}\n", .{ svc.id, svc.config.name });

    // Zig 0.17 中 ArrayList 默认为非托管模式（init 无需传 allocator，用 .empty 初始化）
    var argv: std.ArrayList([]const u8) = .empty;
    defer argv.deinit(allocator);

    var it = std.mem.tokenizeScalar(u8, svc.config.command, ' ');
    while (it.next()) |token| {
        try argv.append(allocator, token);
    }
    if (argv.items.len == 0) return;

    // 打开配置的工作目录
    var work_dir = try std.Io.Dir.cwd().openDir(io, svc.config.workDir, .{});
    defer work_dir.close(io);

    // Zig 0.17 新 API：std.process.spawn 替代了旧的 std.process.Child.init
    var child = try std.process.spawn(io, .{
        .argv = argv.items,
        .cwd = .{ .dir = work_dir },
        .stdout = .pipe,
        .stderr = .pipe,
    });

    // 读取子进程标准输出并按行写入日志
    if (child.stdout) |stdout_pipe| {
        var read_buf: [1024]u8 = undefined;
        var pipe_reader = stdout_pipe.reader(io, &read_buf);
        const reader = &pipe_reader.interface;

        while (true) {
            // Zig 0.17 新版 Reader 按行读取 API
            const raw_line = reader.takeDelimiterInclusive('\n') catch |err| switch (err) {
                error.EndOfStream => break,
                else => return err,
            };
            const clean_line = std.mem.trimEnd(u8, raw_line, "\r\n");
            if (clean_line.len > 0) {
                std.debug.print("   [服务 {d} 输出] {s}\n", .{ svc.id, clean_line });
                try logger.writeLine(clean_line);
            }
        }
    }

    const term = try child.wait(io);
    try logger.writeLine("[Manager] 进程已结束。");
    std.debug.print("==> 服务 [ID: {d}] 退出，状态: {}\n", .{ svc.id, term });
}

// 5. Zig 0.17 全新程序入口：直接接收 init: std.process.Init
pub fn main(init: std.process.Init) !void {
    const allocator = init.gpa; // 0.17 内置通用分配器（Debug 模式下自动检测内存泄漏！）
    const io = init.io; // 0.17 内置异步/多线程 I/O 引擎

    // 读取 services.json（限制最大 1MB）
    const json_bytes = std.Io.Dir.cwd().readFileAlloc(io, "services.json", allocator, .limited(1024 * 1024)) catch |err| {
        std.debug.print("读取 services.json 失败: {}\n", .{err});
        return;
    };
    defer allocator.free(json_bytes);

    // 解析 JSON 数组
    const parsed = try std.json.parseFromSlice([]ServiceConfig, allocator, json_bytes, .{
        .ignore_unknown_fields = true,
    });
    defer parsed.deinit();

    // 遍历并分配安全自增 ID
    var next_id: usize = 1;
    for (parsed.value) |cfg| {
        const svc = ServiceItem{
            .id = next_id,
            .config = cfg,
        };
        next_id += 1;

        if (svc.config.autoStart) {
            try runServiceAndLog(allocator, io, svc);
        } else {
            std.debug.print("跳过未开启自启的服务 [ID: {d}] {s}\n", .{ svc.id, svc.config.name });
        }
    }
}
