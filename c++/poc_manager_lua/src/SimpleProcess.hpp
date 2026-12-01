#pragma once

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace fs = std::filesystem;

class SimpleProcess {
    DWORD pid = 0;
    HANDLE hProcess = nullptr;
    HANDLE hJob = nullptr;
    HANDLE hReadPipe = nullptr;

   public:
    ~SimpleProcess() { Stop(); }

    std::string EnsureUtf8(const std::string& raw) {
        if (raw.empty())
            return raw;
        int wLen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw.data(), (int)raw.size(),
                                       nullptr, 0);
        if (wLen > 0)
            return raw;

        wLen = MultiByteToWideChar(CP_ACP, 0, raw.data(), (int)raw.size(), nullptr, 0);
        if (wLen <= 0)
            return raw;
        std::wstring wStr(wLen, 0);
        MultiByteToWideChar(CP_ACP, 0, raw.data(), (int)raw.size(), wStr.data(), wLen);

        int u8Len =
            WideCharToMultiByte(CP_UTF8, 0, wStr.data(), wLen, nullptr, 0, nullptr, nullptr);
        std::string u8Str(u8Len, 0);
        WideCharToMultiByte(CP_UTF8, 0, wStr.data(), wLen, u8Str.data(), u8Len, nullptr, nullptr);
        return u8Str;
    }

    void Stop() {
        if (hJob) {
            TerminateJobObject(hJob, 0);
            CloseHandle(hJob);
            hJob = nullptr;
        }
        if (hProcess) {
            TerminateProcess(hProcess, 0);
            CloseHandle(hProcess);
            hProcess = nullptr;
        }
        if (hReadPipe) {
            CloseHandle(hReadPipe);
            hReadPipe = nullptr;
        }
        pid = 0;
    }

    bool Start(std::string cmd, std::string cwd) {
        Stop();
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE hRead = nullptr, hWrite = nullptr;
        if (!CreatePipe(&hRead, &hWrite, &sa, 0)) {
            return false;
        }
        SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

        hJob = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(hJob, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));

        SetEnvironmentVariableA("PYTHONUNBUFFERED", "1");
        SetEnvironmentVariableA("PYTHONIOENCODING", "utf-8");

        STARTUPINFOA si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        si.hStdInput = nullptr;
        si.hStdOutput = hWrite;
        si.hStdError = hWrite;

        PROCESS_INFORMATION pi{};
        std::string cmdLine = "cmd.exe /C \"" + cmd + "\"";
        const char* lpcd = cwd.empty() ? nullptr : cwd.c_str();

        BOOL ok = CreateProcessA(nullptr, cmdLine.data(), nullptr, nullptr, TRUE,
                                 CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP | CREATE_SUSPENDED,
                                 nullptr, lpcd, &si, &pi);

        CloseHandle(hWrite);
        if (!ok) {
            CloseHandle(hRead);
            if (hJob) {
                CloseHandle(hJob);
            }
            return false;
        }

        if (hJob) {
            AssignProcessToJobObject(hJob, pi.hProcess);
        }
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);

        hProcess = pi.hProcess;
        hReadPipe = hRead;
        pid = pi.dwProcessId;

        return true;
    }

    void ReadLines(const std::function<void(const std::string&)>& online) {
        if (!hReadPipe)
            return;
        char buffer[256];
        std::string lineBuf;
        DWORD bytesRead = 0;

        while (ReadFile(hReadPipe, buffer, sizeof(buffer), &bytesRead, nullptr) && bytesRead > 0) {
            for (DWORD i = 0; i < bytesRead; ++i) {
                char c = buffer[i];
                if (c == '\n') {
                    if (!lineBuf.empty() && lineBuf.back() == '\r') {
                        lineBuf.pop_back();
                    }
                    if (online) {
                        online(EnsureUtf8(lineBuf));
                    }
                    lineBuf.clear();
                } else {
                    lineBuf.push_back(c);
                }
            }
        }
        if (!lineBuf.empty() && online) {
            online(EnsureUtf8(lineBuf));
        }
    }

    int WaitExitCode() {
        if (!hProcess) {
            return -1;
        }
        WaitForSingleObject(hProcess, INFINITE);
        DWORD exitCode = 0;
        GetExitCodeProcess(hProcess, &exitCode);
        return static_cast<int>(exitCode);
    }

    int GetPid() const { return static_cast<int>(pid); }

    static fs::path GetBinDir() {
        char pathBuf[MAX_PATH] = {0};
        GetModuleFileNameA(nullptr, pathBuf, MAX_PATH);
        return fs::path(pathBuf).parent_path();
    }
};
