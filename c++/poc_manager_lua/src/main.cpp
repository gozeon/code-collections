#include <GLFW/glfw3.h>
#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_opengl3.h>
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/spdlog.h>

#include <array>
#include <atomic>
#include <cstring>
#include <deque>
#include <efsw/efsw.hpp>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <nfd.hpp>
#include <sol/sol.hpp>
#include <string>
#include <thread>
#include <vector>

#include "SimpleProcess.hpp"

namespace fs = std::filesystem;

struct ServiceItem {
    int id;
    std::string name;
    std::string workDir;
    std::string command;
    char filterBuf[256] = {0};

    bool autoStart = false;

    std::string scriptPath;
    sol::state lua;

    std::atomic<bool> running{false};
    int pid = 0;
    std::unique_ptr<SimpleProcess> proc;

    std::jthread logThread;
    std::mutex logMutex;
    std::deque<std::string> logs;
    bool scrollToBottom = true;

    std::shared_ptr<spdlog::logger> fileLogger;
    void initLoggerIfNeeded() {
        if (fileLogger)
            return;
        std::filesystem::create_directories("logs");

        std::string logId = std::to_string(id);

        // 将 UTF-8 路径转为系统原生编码（Windows 下为 GBK，Linux/macOS 下为 UTF-8）
        std::string logPath = "logs/" + logId + ".log";

        // 检查 spdlog 全局注册表是否已存在同名 logger（防止重启服务时重复创建抛出异常）
        fileLogger = spdlog::get(logId);
        if (!fileLogger) {
            // 单文件最大 5MB，最多保留 3 个滚动文件
            fileLogger = spdlog::rotating_logger_mt(logId, logPath, 1024 * 1024 * 5, 3);
            // 只输出纯文本（因为子进程本身通常已经带时间戳了；如果想加时间戳可改为 "[%Y-%m-%d
            // %H:%M:%S] %v"）
            fileLogger->set_pattern("%v");
            // 遇到日志立即刷新到磁盘（或改为 spdlog::level::err 仅报错时强刷，性能更好）
            fileLogger->flush_on(spdlog::level::info);
        }
    }

    void appendLog(const std::string line) {
        initLoggerIfNeeded();
        if (fileLogger) {
            fileLogger->info("{}", line);
        }

        {
            std::lock_guard<std::mutex> lock(logMutex);
            logs.push_back(std::move(line));
            if (logs.size() > 3000) {
                logs.pop_front();
            }
            scrollToBottom = true;
        }
    }

    void clearLogs() {
        std::lock_guard<std::mutex> lock(logMutex);
        logs.clear();
    }

    std::string getAllLogsText() {
        std::lock_guard<std::mutex> lock(logMutex);
        std::string all;
        for (const auto& l : logs) {
            all += l + "\n";
        }
        return all;
    }
};

void stopService(ServiceItem& svc) {
    if (!svc.running.load()) {
        return;
    }

    svc.appendLog("[Manager] 正在终止进程树...");

    svc.proc->Stop();
    svc.proc.reset();

    if (svc.logThread.joinable()) {
        svc.logThread.join();
    }

    svc.pid = 0;
    svc.running.store(false);
    svc.appendLog("[Manager] 进程已完全停止。");
}

void startService(ServiceItem& svc) {
    if (svc.running.load()) {
        return;
    }
    svc.proc = std::make_unique<SimpleProcess>();

    sol::protected_function get_cmd = svc.lua["get_cmd"];
    if (get_cmd.valid()) {
        auto result = get_cmd();
        if (result.valid()) {
            svc.command = result;
        } else {
            svc.appendLog("[Error]脚本中 function get_cmd() 返回错误值");
            svc.proc.reset();
            return;
        }
    } else {
        svc.appendLog("[Error] 未在脚本中找到 function get_cmd()");
        svc.proc.reset();
        return;
    }

    if (svc.proc->Start(svc.command, svc.workDir)) {
        svc.pid = svc.proc->GetPid();
        svc.running.store(true);
        svc.logThread = std::jthread([&svc]() {
            svc.proc->ReadLines([&svc](const std::string& line) { svc.appendLog(line); });

            if (svc.running.exchange(false)) {
                int ec = svc.proc->WaitExitCode();
                svc.appendLog("[Manager] 进程已退出 (退出码: " + std::to_string(ec) + ")");
                svc.pid = 0;
            }
        });
    } else {
        svc.appendLog(("[Manager] 启动失败"));
        svc.proc.reset();
        svc.pid = 0;
    }
}

fs::path getBinDir() {
    return SimpleProcess::GetBinDir();
}

void BindLuaApi(ServiceItem& svc) {
    svc.lua.open_libraries(sol::lib::base, sol::lib::string, sol::lib::math);

    sol::table ui = svc.lua.create_named_table("ui");

    ui.set_function("text", [](const std::string& text) { ImGui::TextUnformatted(text.c_str()); });

    ui.set_function("same_line", []() { ImGui::SameLine(); });

    ui.set_function("separator", []() { ImGui::Separator(); });

    // 文件选择器
    ui.set_function("file_dialog", [](const std::string& label, const std::string& current_path) {
        if (ImGui::Button(label.c_str())) {
            NFD::Guard nfdGuard;
            NFD::UniquePath outPath;

            // NFD_ERROR NFD_OKAY NFD_CANCEL
            if (NFD::OpenDialog(outPath) == NFD_OKAY && outPath.get() != nullptr) {
                return std::make_tuple(true, std::string(outPath.get()));
            }
        }

        return std::make_tuple(false, current_path);
    });

    // 目录选择器
    ui.set_function("folder_dialog",
                    [](const std::string& label, const std::string& current_folder) {
        if (ImGui::Button(label.c_str())) {
            NFD::Guard nfdGuard;
            NFD::UniquePath outPath;

            // NFD_ERROR NFD_OKAY NFD_CANCEL
            if (NFD::PickFolder(outPath) == NFD_OKAY && outPath.get() != nullptr) {
                return std::make_tuple(true, std::string(outPath.get()));
            }
        }

        return std::make_tuple(false, current_folder);
    });

    // 文本输入框：传入标签和当前值，返回 (是否被修改, 最新字符串)
    ui.set_function("input_text", [](const std::string& label, const std::string& current_val) {
        char buf[512] = {0};
        std::strncpy(buf, current_val.c_str(), sizeof(buf) - 1);
        bool changed = ImGui::InputText(label.c_str(), buf, sizeof(buf));

        return std::make_tuple(changed, std::string(buf));
    });

    // 整数输入框：传入标签和当前值，返回 (是否被修改, 最新整数)
    ui.set_function("input_int", [](const std::string& label, int current_val) {
        bool changed = ImGui::InputInt(label.c_str(), &current_val);
        return std::make_tuple(changed, current_val);
    });

    // 复选框：传入标签和当前布尔值，返回 (是否被修改, 最新布尔值)
    ui.set_function("checkbox", [](const std::string& label, bool current_val) {
        bool changed = ImGui::Checkbox(label.c_str(), &current_val);
        return std::make_tuple(changed, current_val);
    });

    // 按钮：返回是否被点击
    ui.set_function("button",
                    [](const std::string& label) { return ImGui::Button(label.c_str()); });

    svc.lua.set_function("log", [&svc](const std::string& msg) { svc.appendLog(msg); });
}

void ReloadServiceItem(ServiceItem& svc, const fs::path& filePath) {
    stopService(svc);

    svc.lua = sol::state();
    svc.scriptPath = filePath.string();
    BindLuaApi(svc);

    auto res = svc.lua.safe_script_file(svc.scriptPath, sol::script_pass_on_error);
    if (!res.valid()) {
        sol::error err = res;
        svc.name = filePath.stem().string() + " (脚本错误)";
        svc.appendLog(std::string("[Lua Init Error]") + err.what());
    } else {
        sol::optional<std::string> lua_name = svc.lua["name"];
        svc.name = lua_name.value_or(filePath.stem().string());
        svc.workDir = svc.lua.get_or<std::string>("workDir", ".");
        svc.autoStart = svc.lua.get_or("autoStart", false);
        svc.appendLog("[Manager] Lua 面板已加载: " + svc.scriptPath);
    }
}

class LuaPanelWatcher : public efsw::FileWatchListener {
   public:
    LuaPanelWatcher(const fs::path& dir, std::vector<std::unique_ptr<ServiceItem>>& list,
                    int& nextId)
        : dir_(fs::weakly_canonical(dir)), list_(list), nextId_(nextId) {
        if (!fs::exists(dir_)) {
            fs::create_directories(dir_);
        }

        for (const auto& entry : fs::directory_iterator(dir_)) {
            if (entry.is_regular_file() && entry.path().extension() == ".lua") {
                AddOrReloadFile(entry.path());
            }
        }

        // 启动 efsw 监听（false 表示不递归子目录，如需递归改为 true）
        watchId_ = watcher_.addWatch(dir_.string(), this, false);
        watcher_.watch();
    }

    ~LuaPanelWatcher() override {
        if (watchId_ >= 0) {
            watcher_.removeWatch(watchId_);
        }
    }

    // efsw 后台线程回调：只记录需要更新的文件路径和时间戳
    void handleFileAction(efsw::WatchID watchid, const std::string& dir,
                          const std::string& filename, efsw::Action action,
                          const std::string& oldFilename) override {
        auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lock(mtx_);

        // 处理当前文件（Add / Modified / Delete / Moved 的新文件名）
        fs::path filePath = fs::path(dir) / filename;
        if (filePath.extension() == ".lua") {
            pendingFiles_[NormalizePath(filePath.string())] = now;
        }

        // 如果是重命名/移动事件（Moved），oldFilename 是旧文件名，也必须加入队列检查并剔除
        if (action == efsw::Action::Moved && !oldFilename.empty()) {
            fs::path oldPath = fs::path(dir) / oldFilename;
            if (oldPath.extension() == ".lua") {
                pendingFiles_[NormalizePath(oldPath.string())] = now;
            }
        }
    }

    // 在主线程（如 ImGui 渲染循环每帧开头）调用此方法
    void PollUpdates() {
        std::vector<fs::path> readyFiles;
        auto now = std::chrono::steady_clock::now();

        {
            std::lock_guard<std::mutex> lock(mtx_);
            for (auto it = pendingFiles_.begin(); it != pendingFiles_.end();) {
                // 距离最后一次文件事件超过 150ms，确认编辑器已写完
                if (now - it->second >= std::chrono::milliseconds(150)) {
                    readyFiles.emplace_back(it->first);
                    it = pendingFiles_.erase(it);
                } else {
                    ++it;
                }
            }
        }

        for (const auto& path : readyFiles) {
            std::error_code ec;
            if (fs::exists(path, ec) && fs::is_regular_file(path, ec)) {
                AddOrReloadFile(path);
            } else {
                RemoveFile(path);
            }
        }
    }

   private:
    static std::string NormalizePath(const fs::path& p) {
        std::error_code ec;
        auto canonical = fs::weakly_canonical(p, ec);
        return ec ? p.lexically_normal().string() : canonical.string();
    }
    void AddOrReloadFile(const fs::path& filePath) {
        std::string targetPath = fs::weakly_canonical(filePath).string();

        // 查找 list_ 中是否已存在相同路径的面板
        auto it =
            std::find_if(list_.begin(), list_.end(), [&](const std::unique_ptr<ServiceItem>& item) {
            return NormalizePath(item->scriptPath) == targetPath;
        });

        if (it != list_.end()) {
            // 已存在 -> 重新加载（保留原有 id 和在列表中的位置）
            ReloadServiceItem(**it, filePath);
        } else {
            // 不存在 -> 新增面板
            auto svc = std::make_unique<ServiceItem>();
            svc->id = nextId_++;
            ReloadServiceItem(*svc, filePath);
            list_.push_back(std::move(svc));
        }
    }

    void RemoveFile(const fs::path& filePath) {
        std::string targetPath = NormalizePath(filePath);
        auto it =
            std::find_if(list_.begin(), list_.end(), [&](const std::unique_ptr<ServiceItem>& item) {
            return NormalizePath(item->scriptPath) == targetPath;
        });

        if (it != list_.end()) {
            stopService(**it);
            list_.erase(it);
        }
    }

    fs::path dir_;
    std::vector<std::unique_ptr<ServiceItem>>& list_;
    int& nextId_;

    efsw::FileWatcher watcher_;
    efsw::WatchID watchId_ = -1;

    std::mutex mtx_;
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> pendingFiles_;
};

void LoadLuaPanels(const fs::path& dir, std::vector<std::unique_ptr<ServiceItem>>& list,
                   int& nextId_) {
    if (!fs::exists(dir)) {
        fs::create_directories(dir);
    }

    for (const auto& entry : fs::directory_iterator(dir)) {
        if (entry.path().extension() != ".lua")
            continue;

        auto svc = std::make_unique<ServiceItem>();
        svc->id = nextId_++;
        svc->scriptPath = entry.path().string();

        BindLuaApi(*svc);

        auto res = svc->lua.safe_script_file(svc->scriptPath, sol::script_pass_on_error);
        if (!res.valid()) {
            sol::error err = res;
            svc->name = entry.path().stem().string() + " (脚本错误)";
            svc->appendLog(std::string("[Lua Init Error]") + err.what());
        } else {
            sol::optional<std::string> lua_name = svc->lua["name"];
            svc->name = lua_name.value_or(entry.path().stem().string());
            // svc->name = svc->lua.get_or<std::string>("name", entry.path().stem().string());
            svc->workDir = svc->lua.get_or<std::string>("workDir", ".");
            svc->autoStart = svc->lua.get_or("autoStart", false);
            svc->appendLog("[Manager] Lua 面板已加载: " + svc->scriptPath);
        }

        list.push_back(std::move(svc));
    }
}

void RenderLuaPanels(std::vector<std::unique_ptr<ServiceItem>>& list) {
    for (auto& svc : list) {
        ImGui::SetNextWindowPos(ImVec2(50.0f + svc->id * 30.0f, 50.0f + svc->id * 30.0f),
                                ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSize(ImVec2(480, 380), ImGuiCond_FirstUseEver);

        bool isRunning = svc->running.load();

        // 使用 ### 固定窗口内部 ID，前面的显示文本随便变都不会导致窗口重置位置和大小
        std::string title =
            (isRunning ? "[运行中 PID:" + std::to_string(svc->pid) + "] " : "[已停止] ") +
            svc->name + "###ServicePanel_" + std::to_string(svc->id);

        if (isRunning) {
            ImGui::PushStyleColor(ImGuiCol_TitleBg, ImVec4(0.15f, 0.45f, 0.25f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_TitleBgActive, ImVec4(0.20f, 0.65f, 0.35f, 1.0f));
        } else {
            ImGui::PushStyleColor(ImGuiCol_TitleBg, ImVec4(0.20f, 0.20f, 0.22f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_TitleBgActive, ImVec4(0.28f, 0.28f, 0.32f, 1.0f));
        }

        if (ImGui::Begin(title.c_str())) {
            // --- 核心：调用 Lua 脚本中的 on_gui() 绘制自定义界面 ---
            sol::protected_function on_gui = svc->lua["on_gui"];
            if (on_gui.valid()) {
                auto res = on_gui();
                if (!res.valid()) {
                    sol::error err = res;
                    ImGui::TextColored(ImVec4(1.0f, 0.3f, 0.3f, 1.0f), "UI 运行错误: %s",
                                       err.what());
                }
            } else {
                ImGui::TextDisabled("未在脚本中找到 function on_gui()");
            }

            if (!isRunning) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.55f, 0.28f, 1.0f));
                if (ImGui::Button("启动", ImVec2(64, 0))) {
                    startService(*svc);
                }
                ImGui::PopStyleColor();
            } else {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.72f, 0.22f, 0.22f, 1.0f));
                if (ImGui::Button("停止", ImVec2(64, 0))) {
                    stopService(*svc);
                }
                ImGui::PopStyleColor();
            }

            ImGui::SameLine();
            if (ImGui::Button("重启", ImVec2(58, 0))) {
                stopService(*svc);
                startService(*svc);
            }
            ImGui::SameLine();
            if (ImGui::Button("清屏", ImVec2(58, 0))) {
                svc->clearLogs();
            }
            ImGui::SameLine();
            if (ImGui::Button("复制全部", ImVec2(72, 0))) {
                ImGui::SetClipboardText(svc->getAllLogsText().c_str());
            }

            ImGui::InputTextWithHint("##Filter", "输入关键词过滤日志...", svc->filterBuf,
                                     sizeof(svc->filterBuf));
            ImGui::BeginChild("LogScrollArea", ImVec2(0, 0), false,
                              ImGuiWindowFlags_HorizontalScrollbar);
            {
                std::lock_guard<std::mutex> lock(svc->logMutex);
                std::string filterStr(svc->filterBuf);
                for (const auto& line : svc->logs) {
                    if (!filterStr.empty() && line.find(filterStr) == std::string::npos) {
                        continue;
                    }
                    if (line.find("[Error]") != std::string::npos ||
                        line.find("ERROR") != std::string::npos ||
                        line.find("Traceback") != std::string::npos) {
                        ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "%s", line.c_str());
                    } else if (line.find("[Manager]") != std::string::npos) {
                        ImGui::TextColored(ImVec4(0.4f, 0.85f, 1.0f, 1.0f), "%s", line.c_str());
                    } else {
                        ImGui::TextUnformatted(line.c_str());
                    }
                }
                if (svc->scrollToBottom && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 25.0f) {
                    ImGui::SetScrollHereY(1.0f);
                }
            }
            ImGui::EndChild();
        }

        ImGui::End();
        ImGui::PopStyleColor(2);
    }
}

ImFont* loadChineseFont(ImGuiIO& io) {
    fs::path localFont = getBinDir() / "font.ttc";
    if (fs::exists(localFont)) {
        return io.Fonts->AddFontFromFileTTF(localFont.string().c_str(), 16.0f);
    }
    const char* sysFont = "C:/Windows/Fonts/msyh.ttc";
    if (fs::exists(sysFont)) {
        return io.Fonts->AddFontFromFileTTF(sysFont, 16.0f);
    }
    return io.Fonts->AddFontDefault();
}

int main() {
    if (!glfwInit())
        return 1;

    GLFWwindow* window = glfwCreateWindow(1220, 740, "进程管理中心", nullptr, nullptr);
    if (!window) {
        glfwTerminate();
        return 1;
    }
    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    loadChineseFont(io);

    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 6.0f;
    style.FrameRounding = 4.0f;
    style.ChildRounding = 6.0f;
    style.PopupRounding = 6.0f;
    style.ItemSpacing = ImVec2(8, 8);

    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 130");

    fs::path scriptPath = getBinDir() / "scripts";
    std::vector<std::unique_ptr<ServiceItem>> services;
    int id = 1;
    // LoadLuaPanels(scriptPath, services, id);

    auto panelWatch = std::make_unique<LuaPanelWatcher>(scriptPath, services, id);

    for (auto& s : services) {
        if (s->autoStart)
            startService(*s);
    }

    bool showExitConfirmPopup = false;
    bool forceQuit = false;  // 用户退出标志

    while (!forceQuit) {
        // 监听键盘、鼠标事件
        glfwPollEvents();

        // 安全地在主线程处理新增或修改的 Lua 脚本
        panelWatch->PollUpdates();

        // 拦截关闭事件
        if (glfwWindowShouldClose(window)) {
            glfwSetWindowShouldClose(window, GLFW_FALSE);
            showExitConfirmPopup = true;
        }

        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();

        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(viewport->WorkPos, ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSize(ImVec2(viewport->WorkSize.x * 0.5f, viewport->WorkSize.y * 0.5f),
                                 ImGuiCond_FirstUseEver);

        if (showExitConfirmPopup) {
            ImGui::OpenPopup("确认退出");
            showExitConfirmPopup = false;  // 重置标志，避免每帧重复 OpenPopup
        }
        // 居中显示模态弹窗
        ImGui::SetNextWindowPos(viewport->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));

        // BeginPopupModal 会阻止用户点击背景窗口
        if (ImGui::BeginPopupModal("确认退出", NULL, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("确定要退出程序吗？未保存的数据可能会丢失。\n\n");
            ImGui::Separator();

            if (ImGui::Button("确定退出", ImVec2(120, 0))) {
                forceQuit = true;
                glfwSetWindowShouldClose(window, GLFW_TRUE);  // 真正关闭主循环
                ImGui::CloseCurrentPopup();
            }

            ImGui::SameLine();

            if (ImGui::Button("取消", ImVec2(120, 0))) {
                ImGui::CloseCurrentPopup();
            }

            ImGui::EndPopup();
        }

        // ================= 顶部全局工具栏 =================
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.16f, 0.48f, 0.72f, 1.0f));
        ImGui::PopStyleColor();

        // ================= 左侧服务列表 =================
        RenderLuaPanels(services);

        ImGui::Render();
        int width, height;
        glfwGetFramebufferSize(window, &width, &height);
        glViewport(0, 0, width, height);
        glClearColor(0.12f, 0.13f, 0.16f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

        glfwSwapBuffers(window);
    }

    for (auto& s : services) {
        stopService(*s);
    }

    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(window);
    glfwTerminate();
    return 0;
}
