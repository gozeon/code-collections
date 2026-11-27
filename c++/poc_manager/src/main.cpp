#include <windows.h>
#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_opengl3.h>
#include <GLFW/glfw3.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;

// 将 Windows 命令行常见的 GBK 编码转为 UTF-8（若是合法 UTF-8 则原样保留）
std::string ensureUtf8(const std::string &raw)
{
    if (raw.empty())
        return raw;
    int wLen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw.data(), (int)raw.size(), nullptr, 0);
    if (wLen > 0)
        return raw;

    wLen = MultiByteToWideChar(CP_ACP, 0, raw.data(), (int)raw.size(), nullptr, 0);
    if (wLen <= 0)
        return raw;
    std::wstring wStr(wLen, 0);
    MultiByteToWideChar(CP_ACP, 0, raw.data(), (int)raw.size(), wStr.data(), wLen);

    int u8Len = WideCharToMultiByte(CP_UTF8, 0, wStr.data(), wLen, nullptr, 0, nullptr, nullptr);
    std::string u8Str(u8Len, 0);
    WideCharToMultiByte(CP_UTF8, 0, wStr.data(), wLen, u8Str.data(), u8Len, nullptr, nullptr);
    return u8Str;
}

struct ServiceItem
{
    std::string name;
    std::string workDir;
    std::string command;
    bool autoStart = false;

    std::atomic<bool> running{false};
    DWORD pid = 0;
    HANDLE hProcess = nullptr;
    HANDLE hJob = nullptr;
    HANDLE hReadPipe = nullptr;
    std::jthread logThread;

    std::mutex logMutex;
    std::deque<std::string> logs;
    bool scrollToBottom = true;

    void appendLog(const std::string &line)
    {
        std::string cleanLine = ensureUtf8(line);
        std::lock_guard<std::mutex> lock(logMutex);
        logs.push_back(std::move(cleanLine));
        if (logs.size() > 3000)
        {
            logs.pop_front();
        }
        scrollToBottom = true;
    }

    void clearLogs()
    {
        std::lock_guard<std::mutex> lock(logMutex);
        logs.clear();
    }

    std::string getAllLogsText()
    {
        std::lock_guard<std::mutex> lock(logMutex);
        std::string all;
        for (const auto &l : logs)
        {
            all += l + "\n";
        }
        return all;
    }
};

fs::path getExeDir()
{
    char pathBuf[MAX_PATH] = {0};
    GetModuleFileNameA(nullptr, pathBuf, MAX_PATH);
    return fs::path(pathBuf).parent_path();
}

ImFont *loadChineseFont(ImGuiIO &io)
{
    fs::path localFont = getExeDir() / "font.ttc";
    if (fs::exists(localFont))
    {
        return io.Fonts->AddFontFromFileTTF(localFont.string().c_str(), 18.0f, nullptr, io.Fonts->GetGlyphRangesChineseFull());
    }
    const char *sysFont = "C:/Windows/Fonts/msyh.ttc";
    if (fs::exists(sysFont))
    {
        return io.Fonts->AddFontFromFileTTF(sysFont, 18.0f, nullptr, io.Fonts->GetGlyphRangesChineseFull());
    }
    return io.Fonts->AddFontDefault();
}

// ================= 核心 1：使用 Job Object 彻底停止整个进程树 =================
void stopService(ServiceItem &svc)
{
    if (!svc.running.load())
        return;
    svc.appendLog("[Manager] 正在终止进程树...");

    if (svc.hJob)
    {
        TerminateJobObject(svc.hJob, 0);
        CloseHandle(svc.hJob);
        svc.hJob = nullptr;
    }
    if (svc.hProcess)
    {
        TerminateProcess(svc.hProcess, 0);
        CloseHandle(svc.hProcess);
        svc.hProcess = nullptr;
    }
    if (svc.hReadPipe)
    {
        CloseHandle(svc.hReadPipe);
        svc.hReadPipe = nullptr;
    }
    svc.pid = 0;
    svc.running.store(false);
    svc.appendLog("[Manager] 进程已完全停止。");
}

// ================= 核心 2：静默启动（内置 Conda/Python 无缓冲环境变量） =================
void startService(ServiceItem &svc)
{
    if (svc.running.load())
        return;

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE hRead = nullptr, hWrite = nullptr;
    if (!CreatePipe(&hRead, &hWrite, &sa, 0))
    {
        svc.appendLog("[Error] 创建输出管道失败！");
        return;
    }
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

    HANDLE hJob = CreateJobObjectA(nullptr, nullptr);
    if (hJob)
    {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(hJob, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
    }

    // 关键优化：为子进程注入无缓冲和 UTF-8 环境变量（让 Conda/Python 日志实时吐出不卡顿）
    SetEnvironmentVariableA("PYTHONUNBUFFERED", "1");
    SetEnvironmentVariableA("PYTHONIOENCODING", "utf-8");

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = hWrite;
    si.hStdError = hWrite;
    si.hStdInput = nullptr;

    PROCESS_INFORMATION pi{};
    std::string cmdLine = svc.command;
    const char *cwd = svc.workDir.empty() ? nullptr : svc.workDir.c_str();

    BOOL ok = CreateProcessA(
        nullptr,
        cmdLine.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP,
        nullptr,
        cwd,
        &si,
        &pi);

    CloseHandle(hWrite);

    if (!ok)
    {
        CloseHandle(hRead);
        if (hJob)
            CloseHandle(hJob);
        svc.appendLog("[Error] 启动失败 (错误码 " + std::to_string(GetLastError()) + "): " + svc.command);
        return;
    }

    if (hJob)
    {
        AssignProcessToJobObject(hJob, pi.hProcess);
    }
    CloseHandle(pi.hThread);

    svc.hProcess = pi.hProcess;
    svc.hJob = hJob;
    svc.hReadPipe = hRead;
    svc.pid = pi.dwProcessId;
    svc.running.store(true);
    svc.appendLog("[Manager] 已启动 (PID: " + std::to_string(pi.dwProcessId) + "): " + svc.command);

    svc.logThread = std::jthread([&svc, hRead, hProc = pi.hProcess]()
                                 {
        char buffer[4096];
        std::string lineBuf;
        DWORD bytesRead = 0;

        while (ReadFile(hRead, buffer, sizeof(buffer) - 1, &bytesRead, nullptr) && bytesRead > 0) {
            for (DWORD i = 0; i < bytesRead; ++i) {
                char c = buffer[i];
                if (c == '\n') {
                    if (!lineBuf.empty() && lineBuf.back() == '\r') lineBuf.pop_back();
                    svc.appendLog(lineBuf);
                    lineBuf.clear();
                } else {
                    lineBuf.push_back(c);
                }
            }
        }
        if (!lineBuf.empty()) {
            svc.appendLog(lineBuf);
        }

        if (svc.running.load()) {
            DWORD exitCode = 0;
            GetExitCodeProcess(hProc, &exitCode);
            svc.appendLog("[Manager] 进程已退出 (退出码: " + std::to_string(exitCode) + ")");
            svc.pid = 0;
            svc.running.store(false);
        } });
}

// ================= 核心 3：配置持久化读写 =================
void saveServices(const fs::path &configPath, const std::vector<std::unique_ptr<ServiceItem>> &list)
{
    json j = json::array();
    for (const auto &svc : list)
    {
        j.push_back({{"name", svc->name},
                     {"workDir", svc->workDir},
                     {"command", svc->command},
                     {"autoStart", svc->autoStart}});
    }
    std::ofstream out(configPath);
    out << j.dump(2);
}

std::vector<std::unique_ptr<ServiceItem>> loadServices(const fs::path &configPath)
{
    std::vector<std::unique_ptr<ServiceItem>> list;
    if (!fs::exists(configPath))
    {
        json defaultCfg = json::array({{{"name", "1. 本地网络连通测试 (Ping)"},
                                        {"workDir", "."},
                                        {"command", "cmd /c ping 127.0.0.1 -n 6"},
                                        {"autoStart", false}},
                                       {{"name", "2. Conda 虚拟环境 Python 服务示例"},
                                        {"workDir", "D:/ai_service"},
                                        {"command", "D:/miniconda3/envs/myenv/python.exe -u main.py"},
                                        {"autoStart", false}},
                                       {{"name", "3. GitBash 脚本示例"},
                                        {"workDir", "D:/scripts"},
                                        {"command", "\"C:/Program Files/Git/bin/bash.exe\" -c \"./run.sh\""},
                                        {"autoStart", false}}});
        std::ofstream out(configPath);
        out << defaultCfg.dump(2);
    }

    std::ifstream in(configPath);
    if (in.is_open())
    {
        json j;
        in >> j;
        for (const auto &item : j)
        {
            auto svc = std::make_unique<ServiceItem>();
            svc->name = item.value("name", "未命名服务");
            svc->workDir = item.value("workDir", ".");
            svc->command = item.value("command", "");
            svc->autoStart = item.value("autoStart", false);
            svc->appendLog("[Manager] 配置已加载，点击“启动”运行。");
            list.push_back(std::move(svc));
        }
    }
    return list;
}

int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int)
{
    if (!glfwInit())
        return 1;

    GLFWwindow *window = glfwCreateWindow(1220, 740, "进程与日志管理中心 (支持 Conda / CMD / GitBash)", nullptr, nullptr);
    if (!window)
    {
        glfwTerminate();
        return 1;
    }
    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    loadChineseFont(io);

    ImGui::StyleColorsDark();
    ImGuiStyle &style = ImGui::GetStyle();
    style.WindowRounding = 6.0f;
    style.FrameRounding = 4.0f;
    style.ChildRounding = 6.0f;
    style.PopupRounding = 6.0f;
    style.ItemSpacing = ImVec2(8, 8);

    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 130");

    fs::path configPath = getExeDir() / "services.json";
    auto services = loadServices(configPath);
    int selectedIdx = services.empty() ? -1 : 0;
    char filterBuf[256] = {0};

    // 弹窗编辑状态变量
    bool openEditModal = false;
    int editingIndex = -1;
    char editName[256] = {0};
    char editDir[512] = {0};
    char editCmd[1024] = {0};
    bool editAutoStart = false;

    for (auto &s : services)
    {
        if (s->autoStart)
            startService(*s);
    }

    bool showExitConfirmPopup = false;
    bool forceQuit = false; // 用户退出标志

    while (!forceQuit)
    {
        // 监听键盘、鼠标事件
        glfwPollEvents();

        // 拦截关闭事件
        if (glfwWindowShouldClose(window))
        {
            glfwSetWindowShouldClose(window, GLFW_FALSE);
            showExitConfirmPopup = true;
        }

        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();

        const ImGuiViewport *viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(viewport->WorkPos);
        ImGui::SetNextWindowSize(viewport->WorkSize);
        ImGui::Begin("MainWorkspace", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove);

        if (showExitConfirmPopup)
        {
            ImGui::OpenPopup("确认退出");
            showExitConfirmPopup = false; // 重置标志，避免每帧重复 OpenPopup
        }
        // 居中显示模态弹窗
        ImVec2 center = ImGui::GetMainViewport()->GetCenter();
        ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));

        // BeginPopupModal 会阻止用户点击背景窗口
        if (ImGui::BeginPopupModal("确认退出", NULL, ImGuiWindowFlags_AlwaysAutoResize))
        {
            ImGui::Text("确定要退出程序吗？未保存的数据可能会丢失。\n\n");
            ImGui::Separator();

            if (ImGui::Button("确定退出", ImVec2(120, 0)))
            {
                forceQuit = true;
                glfwSetWindowShouldClose(window, GLFW_TRUE); // 真正关闭主循环
                ImGui::CloseCurrentPopup();
            }

            ImGui::SameLine();

            if (ImGui::Button("取消", ImVec2(120, 0)))
            {
                ImGui::CloseCurrentPopup();
            }

            ImGui::EndPopup();
        }

        // ================= 顶部全局工具栏 =================
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.16f, 0.48f, 0.72f, 1.0f));
        if (ImGui::Button("+ 新增服务"))
        {
            editingIndex = -1;
            std::strncpy(editName, "新后台服务", sizeof(editName) - 1);
            std::strncpy(editDir, "D:/project", sizeof(editDir) - 1);
            std::strncpy(editCmd, "D:/miniconda3/envs/myenv/python.exe -u app.py", sizeof(editCmd) - 1);
            editAutoStart = false;
            openEditModal = true;
        }
        ImGui::PopStyleColor();

        ImGui::SameLine();
        if (ImGui::Button("全部启动"))
        {
            for (auto &s : services)
                startService(*s);
        }
        ImGui::SameLine();
        if (ImGui::Button("全部停止"))
        {
            for (auto &s : services)
                stopService(*s);
        }
        ImGui::SameLine();
        if (ImGui::Button("重载配置"))
        {
            for (auto &s : services)
                stopService(*s);
            services = loadServices(configPath);
            selectedIdx = services.empty() ? -1 : 0;
        }
        ImGui::Separator();

        // ================= 左侧服务列表 =================
        ImGui::BeginChild("LeftServiceList", ImVec2(390, 0), true);
        for (int i = 0; i < (int)services.size(); ++i)
        {
            auto &svc = *services[i];
            bool isRunning = svc.running.load();
            bool isSelected = (selectedIdx == i);

            ImGui::PushID(i);
            ImGui::BeginGroup();

            ImVec4 statusColor = isRunning ? ImVec4(0.2f, 0.85f, 0.35f, 1.0f) : ImVec4(0.55f, 0.55f, 0.55f, 1.0f);
            if (isRunning)
            {
                ImGui::TextColored(statusColor, "● [运行中 PID:%lu]", svc.pid);
            }
            else
            {
                ImGui::TextColored(statusColor, "○ [已停止]");
            }
            ImGui::SameLine();
            if (ImGui::Selectable(svc.name.c_str(), isSelected, 0, ImVec2(220, 0)))
            {
                selectedIdx = i;
            }

            if (!isRunning)
            {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.55f, 0.28f, 1.0f));
                if (ImGui::Button("启动", ImVec2(64, 0)))
                {
                    selectedIdx = i;
                    startService(svc);
                }
                ImGui::PopStyleColor();
            }
            else
            {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.72f, 0.22f, 0.22f, 1.0f));
                if (ImGui::Button("停止", ImVec2(64, 0)))
                {
                    selectedIdx = i;
                    stopService(svc);
                }
                ImGui::PopStyleColor();
            }

            ImGui::SameLine();
            if (ImGui::Button("重启", ImVec2(58, 0)))
            {
                selectedIdx = i;
                stopService(svc);
                startService(svc);
            }
            ImGui::SameLine();
            if (ImGui::Button("清屏", ImVec2(58, 0)))
            {
                svc.clearLogs();
            }
            ImGui::SameLine();
            if (ImGui::Button("编辑", ImVec2(58, 0)))
            {
                editingIndex = i;
                std::strncpy(editName, svc.name.c_str(), sizeof(editName) - 1);
                std::strncpy(editDir, svc.workDir.c_str(), sizeof(editDir) - 1);
                std::strncpy(editCmd, svc.command.c_str(), sizeof(editCmd) - 1);
                editAutoStart = svc.autoStart;
                openEditModal = true;
            }

            ImGui::EndGroup();
            ImGui::Separator();
            ImGui::PopID();
        }
        ImGui::EndChild();

        ImGui::SameLine();

        // ================= 右侧详情与实时日志区 =================
        ImGui::BeginChild("RightLogPanel", ImVec2(0, 0), true);
        if (selectedIdx >= 0 && selectedIdx < (int)services.size())
        {
            auto &cur = *services[selectedIdx];
            ImGui::Text("服务名称: %s", cur.name.c_str());
            ImGui::TextDisabled("工作目录: %s", cur.workDir.c_str());
            ImGui::TextDisabled("启动命令: %s", cur.command.c_str());

            ImGui::SetNextItemWidth(260);
            ImGui::InputTextWithHint("##Filter", "输入关键词过滤日志...", filterBuf, sizeof(filterBuf));
            ImGui::SameLine();
            ImGui::Checkbox("自动滚屏", &cur.scrollToBottom);
            ImGui::SameLine();
            if (ImGui::Button("复制全部日志"))
            {
                ImGui::SetClipboardText(cur.getAllLogsText().c_str());
            }

            ImGui::Separator();

            ImGui::BeginChild("LogScrollArea", ImVec2(0, 0), false, ImGuiWindowFlags_HorizontalScrollbar);
            {
                std::lock_guard<std::mutex> lock(cur.logMutex);
                std::string filterStr(filterBuf);
                for (const auto &line : cur.logs)
                {
                    if (!filterStr.empty() && line.find(filterStr) == std::string::npos)
                    {
                        continue;
                    }
                    if (line.find("[Error]") != std::string::npos || line.find("ERROR") != std::string::npos || line.find("Traceback") != std::string::npos)
                    {
                        ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "%s", line.c_str());
                    }
                    else if (line.find("[Manager]") != std::string::npos)
                    {
                        ImGui::TextColored(ImVec4(0.4f, 0.85f, 1.0f, 1.0f), "%s", line.c_str());
                    }
                    else
                    {
                        ImGui::TextUnformatted(line.c_str());
                    }
                }
                if (cur.scrollToBottom && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 25.0f)
                {
                    ImGui::SetScrollHereY(1.0f);
                }
            }
            ImGui::EndChild();
        }
        ImGui::EndChild();

        // ================= 新增/编辑配置弹窗 =================
        if (openEditModal)
        {
            ImGui::OpenPopup("配置服务参数");
            openEditModal = false;
        }
        if (ImGui::BeginPopupModal("配置服务参数", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        {
            ImGui::InputText("服务名称", editName, sizeof(editName));
            ImGui::InputText("工作目录", editDir, sizeof(editDir));
            ImGui::InputText("启动命令", editCmd, sizeof(editCmd));
            ImGui::Checkbox("打开面板时自动启动", &editAutoStart);
            ImGui::Separator();
            if (ImGui::Button("保存配置", ImVec2(120, 0)))
            {
                if (editingIndex == -1)
                {
                    auto svc = std::make_unique<ServiceItem>();
                    svc->name = editName;
                    svc->workDir = editDir;
                    svc->command = editCmd;
                    svc->autoStart = editAutoStart;
                    svc->appendLog("[Manager] 新建服务已保存。");
                    services.push_back(std::move(svc));
                    selectedIdx = (int)services.size() - 1;
                }
                else
                {
                    auto &svc = *services[editingIndex];
                    stopService(svc);
                    svc.name = editName;
                    svc.workDir = editDir;
                    svc.command = editCmd;
                    svc.autoStart = editAutoStart;
                    svc.appendLog("[Manager] 配置已更新。");
                }
                saveServices(configPath, services);
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("取消", ImVec2(100, 0)))
            {
                ImGui::CloseCurrentPopup();
            }
            if (editingIndex >= 0)
            {
                ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.75f, 0.2f, 0.2f, 1.0f));
                if (ImGui::Button("删除该服务", ImVec2(110, 0)))
                {
                    stopService(*services[editingIndex]);
                    services.erase(services.begin() + editingIndex);
                    selectedIdx = services.empty() ? -1 : 0;
                    saveServices(configPath, services);
                    ImGui::CloseCurrentPopup();
                }
                ImGui::PopStyleColor();
            }
            ImGui::EndPopup();
        }

        ImGui::End();

        ImGui::Render();
        int width, height;
        glfwGetFramebufferSize(window, &width, &height);
        glViewport(0, 0, width, height);
        glClearColor(0.12f, 0.13f, 0.16f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

        glfwSwapBuffers(window);
    }

    for (auto &s : services)
    {
        stopService(*s);
    }

    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(window);
    glfwTerminate();
    return 0;
}
