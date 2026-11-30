name = "Ping 连通性测试"
workDir = "."

-- 面板的 UI 状态变量（因为 svc.lua 常驻内存，这些值会一直保留）
local cmd  = "ping"
local ip   = "127.0.0.1"
local port = 80
local once = true
local full_cmd = ""

local filepath = ""
local folderpath = ""

function get_cmd()
    if once then
        return string.format("%s -n 1 %s", cmd, ip)
    else
        return string.format("%s %s", cmd, ip)
    end
end

function on_gui()
    ui.text("自定义网络探测工具")

    -- 自由排版控件
    _, cmd  = ui.input_text("命令", cmd)
    _, ip   = ui.input_text("目标 IP", ip)
    _, port = ui.input_int("端口", port)
    _, once = ui.checkbox("仅发送一次 (-n 1)", once)
	_, filepath = ui.file_dialog("选择文件", filepath)
	ui.text(filepath)
	_, folderpath = ui.folder_dialog("选择目录", folderpath)
	ui.text(folderpath)

end

