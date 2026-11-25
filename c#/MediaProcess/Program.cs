using FFMpegCore;
using FFMpegCore.Enums;
using MediaProcess;
using MediaProcess.Models;
using Microsoft.Extensions.Configuration;
using System.Collections.Concurrent;
using System.Diagnostics;
using System.Diagnostics.CodeAnalysis;
using System.Globalization;
using System.Reflection;
using System.Runtime.Intrinsics.X86;
using System.Text;
using System.Text.Json;
using System.Text.Json.Serialization;
using System.Threading.Channels;

// ==================== 配置区 ====================
var config = new ConfigurationBuilder()
	.SetBasePath(Directory.GetCurrentDirectory())
	.AddJsonFile("settings.json", optional: false, reloadOnChange: true)
	.Build();
var settings = config.GetSection("AppSettings").Get<Settings>() ?? new Settings();

string WatchDir = Path.GetFullPath(settings.WatchDir, AppContext.BaseDirectory);       // 监控输入目录
string WorkDir = Path.GetFullPath(settings.WorkDir, AppContext.BaseDirectory);       // 状态文件(.todo/.doing/.done)及日志目录
string OutDir = Path.GetFullPath(settings.OutDir, AppContext.BaseDirectory);
string FfmpegDir = Path.GetFullPath(settings.FfmpegDir, AppContext.BaseDirectory);

GlobalFFOptions.Configure(o => o.BinaryFolder = FfmpegDir);
string FunasrCmd = settings.FunasrCmd;

string[] MediaExts = [".mp4", ".mkv", ".mov", ".avi", ".mp3", ".wav", ".m4a", ".flac"];
string[] todoExts = [".todo"];

var jsonOptions = new JsonSerializerOptions
{
	WriteIndented = true,
	PropertyNameCaseInsensitive = true,
	DefaultIgnoreCondition = JsonIgnoreCondition.WhenWritingNull
};

// ==================== 初始化与重启恢复 ====================
Directory.CreateDirectory(WatchDir);
Directory.CreateDirectory(WorkDir);
Directory.CreateDirectory(OutDir);

var taskQueue = new ConcurrentQueue<string>();
var enqueuedIds = new ConcurrentDictionary<string, bool>();

Console.WriteLine($"[{DateTime.Now:HH:mm:ss}] 媒体自动化处理服务启动...");
Console.WriteLine($"[{DateTime.Now:HH:mm:ss}] 监控 {WorkDir}");
RecoverAndScan();

// ==================== 目录监控 ====================
using var watcher = new FileSystemWatcher(WorkDir)
{
	Filter = "*.todo",
	IncludeSubdirectories = false,
	EnableRaisingEvents = true,
	NotifyFilter = NotifyFilters.FileName | NotifyFilters.CreationTime | NotifyFilters.LastWrite
};

watcher.Created += (_, e) => OnNewTodoDetected(e.FullPath);
watcher.Renamed += (_, e) => OnNewTodoDetected(e.FullPath);

// watch 不是很完美，循环
//using var fallbackTimer = new Timer(_ => RecoverAndScan(), null, TimeSpan.FromSeconds(30), TimeSpan.FromSeconds(30));

// ==================== 单线程顺序消费者 ====================
using var cts = new CancellationTokenSource();
Console.CancelKeyPress += (_, e) => { e.Cancel = true; cts.Cancel(); };

await ProcessQueueLoopAsync(cts.Token);

// ==================== 核心方法区 ====================

void RecoverAndScan()
{
	Console.WriteLine($"[{DateTime.Now:HH:mm:ss}] 正在执行启动扫盘与状态恢复...");

	foreach (var doingFile in Directory.GetFiles(WorkDir, "*.doing"))
	{
		var todoFile = Path.ChangeExtension(doingFile, ".todo");
		File.Move(doingFile, todoFile, overwrite: true);
		Console.WriteLine($"[恢复] 发现未完成任务，已重置: {Path.GetFileName(todoFile)}");
	}

	foreach (var todoFile in Directory.GetFiles(WorkDir, "*.todo").OrderBy(File.GetCreationTime))
	{
		EnqueueTodo(todoFile);
	}
}

void OnNewTodoDetected(string filePath)
{
	if (!isTodoFile(filePath)) return;

	//CreateTodoIfNotExists(filePath);
	EnqueueTodo(filePath);
}

bool isTodoFile(string path) => todoExts.Contains(Path.GetExtension(path).ToLowerInvariant());

void EnqueueTodo(string todoPath)
{
	var id = Path.GetFileNameWithoutExtension(todoPath);
	if (enqueuedIds.TryAdd(id, true))
	{
		taskQueue.Enqueue(todoPath);
	}
}

[RequiresUnreferencedCode("Calls System.Text.Json.JsonSerializer.Deserialize<TValue>(String, JsonSerializerOptions)")]
async Task ProcessQueueLoopAsync(CancellationToken token)
{
	while (!token.IsCancellationRequested)
	{
		if (!taskQueue.TryDequeue(out var todoPath) || !File.Exists(todoPath))
		{
			await Task.Delay(1000, token);
			continue;
		}

		var id = Path.GetFileNameWithoutExtension(todoPath);
		var taskOutDir = Path.GetFullPath(Path.Combine(OutDir, id));
		Directory.CreateDirectory(taskOutDir);
		var doingPath = Path.Combine(WorkDir, $"{id}.doing");
		var donePath = Path.Combine(taskOutDir, $"{id}.json");
		var logPath = Path.Combine(taskOutDir, $"{id}.log");

		try
		{
			File.Move(todoPath, doingPath, overwrite: true);
			var state = JsonSerializer.Deserialize<TaskState>(await File.ReadAllTextAsync(doingPath, token), jsonOptions)!;
			state.StartedAt = DateTime.Now;
			state.LogFile = Path.GetFullPath(logPath);

			using var logger = new DualLogger(logPath, id);
			logger.Info($"开始处理文件: {state.File}");

			await WaitForFileReadyAsync(state.File, logger, token);

			var result = await ExecutePipelineAsync(id, state.File, logger, token);

			state.CompletedAt = DateTime.Now;
			state.DurationSeconds = Math.Round((state.CompletedAt.Value - state.StartedAt.Value).TotalSeconds, 2);
			state.MediaInfo = result.MediaInfo;
			state.Outputs = result.Outputs;

			var doneJson = JsonSerializer.Serialize(state, jsonOptions);
			await File.WriteAllTextAsync(donePath, doneJson, Encoding.UTF8, token);
			File.Delete(doingPath);

			logger.Info($"任务全部完成！所有详情与结果已归档至 {id}.done");
		}
		catch (OperationCanceledException)
		{
			break;
		}
		catch (Exception ex)
		{
			Console.Error.WriteLine($"[{id}] 处理失败: {ex.Message}");
			await File.AppendAllTextAsync(logPath, $"\n[ERROR] {DateTime.Now:yyyy-MM-dd HH:mm:ss} {ex}\n", token);
		}
		finally
		{
			enqueuedIds.TryRemove(id, out _);
		}
	}
}

async Task WaitForFileReadyAsync(string filePath, DualLogger logger, CancellationToken token)
{
	logger.Info("正在检测文件是否写入完成...");
	long lastSize = -1;

	while (!token.IsCancellationRequested)
	{
		if (!File.Exists(filePath))
			throw new FileNotFoundException("源文件已消失", filePath);

		long currentSize = new FileInfo(filePath).Length;
		if (currentSize > 0 && currentSize == lastSize)
		{
			try
			{
				using var fs = File.Open(filePath, FileMode.Open, FileAccess.Read, FileShare.None);
				logger.Info($"文件已就绪，大小: {currentSize / 1024.0 / 1024.0:F2} MB");
				return;
			}
			catch (IOException) { }
		}

		lastSize = currentSize;
		await Task.Delay(2000, token);
	}
}

async Task<PipelineResult> ExecutePipelineAsync(string id, string inputFile, DualLogger logger, CancellationToken token)
{
	var baseName = Path.GetFileNameWithoutExtension(inputFile);
	var taskOutDir = Path.GetFullPath(Path.Combine(OutDir, id));
	Directory.CreateDirectory(taskOutDir);

	// 步骤 1: ffprobe 获取媒体详情
	logger.Info("=== [步骤 1/4] 使用 ffprobe 获取媒体详情 ===");
	var mediaInfo = await FFProbe.AnalyseAsync(inputFile, cancellationToken: token);
	var infoPath = Path.Combine(taskOutDir, "media_info.json");
	await File.WriteAllTextAsync(infoPath, mediaInfo.Json, token);

	using var probeDoc = JsonDocument.Parse(mediaInfo.Json);
	var mediaInfoElement = probeDoc.RootElement.Clone();

	bool hasVideo = mediaInfo.PrimaryVideoStream != null;
	double duration = mediaInfo.Duration.TotalSeconds;

	// 步骤 2: 压缩视频适配 24G 显存模型分析
	string? compressedVideoPath = null;
	string? overviewImagePath = null;
	if (hasVideo)
	{
		logger.Info("=== [步骤 2/4] 压缩视频以适配 24G GPU 模型分析 ===");
		compressedVideoPath = Path.Combine(taskOutDir, "preview.mp4");

		int numSnippets = 3;
		double snippetDuration = 5.0;
		int outputWidth = 200;
		int outputHeight = 200;
		string paddingColor = "000000";
		// 统一缩放并黑边居中填充的滤镜（保证所有切片编码参数与分辨率完全一致，后续才能 -c copy 无损拼接）
		string scalePadFilter = $"scale={outputWidth}:{outputHeight}:force_original_aspect_ratio=decrease," +
								$"pad={outputWidth}:{outputHeight}:-1:-1:{paddingColor}";

		if (duration <= snippetDuration)
		{
			await FFMpegArguments
			   .FromFileInput(inputFile)
			   .OutputToFile(compressedVideoPath, overwrite: true, options => options
				   .WithCustomArgument($"-vf \"{scalePadFilter}\"")
				   .WithVideoCodec(VideoCodec.LibX264)
					.WithSpeedPreset(EncoderPreset.VeryFast)
					.DisableAudio()
					.WithFastStart()
			   )
				.NotifyOnStandardOutput(logger.Raw)
				.NotifyOnStandardError(logger.Raw)
			   .CancellableThrough(token)
			   .ProcessAsynchronously();
		}
		else
		{
			string tempSnippetDir = Path.Combine(Path.GetTempPath(), $"snippets_{Guid.NewGuid():N}");
			Directory.CreateDirectory(tempSnippetDir);

			try
			{
				var snippetFiles = new List<string>();
				// 确保最后一段起始点留出 snippetDuration 的余量，避免越界截出空文件
				double maxStartTime = Math.Max(0, duration - snippetDuration);
				double interval = numSnippets > 1 ? maxStartTime / (numSnippets - 1) : 0;

				for (int index = 0; index < numSnippets; index++)
				{
					double currentTime = index * interval;
					string snippetPath = Path.Combine(tempSnippetDir, $"snippet_{index}.mp4");
					string seekStr = currentTime.ToString("0.###", CultureInfo.InvariantCulture);

					await FFMpegArguments
						// 将 Seek 放在 FromFileInput 选项中（等价于输入前 -ss），实现关键帧秒级定位
						.FromFileInput(inputFile, verifyExists: true, options => options.WithCustomArgument($"-ss {seekStr}")
						)
						.OutputToFile(snippetPath, overwrite: true, options => options
							.WithDuration(TimeSpan.FromSeconds(snippetDuration))
							.WithCustomArgument($"-vf \"{scalePadFilter}\"")
							.WithVideoCodec(VideoCodec.LibX264)
							.WithSpeedPreset(EncoderPreset.VeryFast)
							.DisableAudio()
						)
						.NotifyOnStandardOutput(logger.Raw)
						.NotifyOnStandardError(logger.Raw)
						.CancellableThrough(token)
						.ProcessAsynchronously();

					snippetFiles.Add(snippetPath);
				}
				string concatFile = Path.Combine(tempSnippetDir, "files.txt");
				await File.WriteAllLinesAsync(concatFile, snippetFiles.Select(f => $"file '{f.Replace("\\", "/").Replace("'", "'\\''")}'"), token);
				await FFMpegArguments
					.FromFileInput(concatFile, verifyExists: true, options =>
						options.WithCustomArgument("-f concat -safe 0"))
					.OutputToFile(compressedVideoPath, overwrite: true, options =>
						options.WithCustomArgument("-c copy -movflags +faststart"))
					.NotifyOnStandardOutput(logger.Raw)
					.NotifyOnStandardError(logger.Raw)
					.CancellableThrough(token)
					.ProcessAsynchronously();
			}
			finally
			{
				if (Directory.Exists(tempSnippetDir))
				{
					Directory.Delete(tempSnippetDir, recursive: true);
				}
			}
		}

		//await FFMpegArguments
		//	.FromFileInput(inputFile)
		//	.OutputToFile(compressedVideoPath, overwrite: true, options => options
		//		// 保持原有逻辑：1fps，长边限制 720px，短边自适应且保证偶数
		//		.WithCustomArgument("-vf \"fps=1,scale='if(gte(iw,ih),min(720,iw),-2)':'if(gte(iw,ih),-2,min(720,ih))'\"")
		//		.WithVideoCodec(VideoCodec.LibX264)
		//		.WithConstantRateFactor(28)
		//		.WithSpeedPreset(EncoderPreset.VeryFast)
		//		.DisableAudio()
		//		.WithFastStart() // 方便前端或预览播放器秒开
		//	)
		//	.NotifyOnStandardOutput(logger.Raw)
		//	.NotifyOnStandardError(logger.Raw)
		//	.CancellableThrough(token)
		//	.ProcessAsynchronously();

		logger.Info("=== [步骤 2/4] 生成缩略地图 ===");
		overviewImagePath = Path.Combine(taskOutDir, $"overview.jpg");

		int grid = 10;
		double frameInterval = Math.Max(0.05, duration / (grid * grid));
		string frameIntervalStr = frameInterval.ToString("0.####", CultureInfo.InvariantCulture);

		string scaleFilter = "scale='if(gte(iw,ih),480,-1)':'if(gte(iw,ih),-1,480)'"; // scale=iw/{grid}:ih/{grid}
		await FFMpegArguments
			.FromFileInput(inputFile)
			.OutputToFile(overviewImagePath, overwrite: true, options => options
				.WithCustomArgument($"-vf \"fps=1/{frameIntervalStr},{scaleFilter},tile={grid}x{grid}\"")
				.WithCustomArgument("-fps_mode vfr")
				.WithCustomArgument("-q:v 2")  // 提高 JPEG 画质（1~31，越小越清晰）
				.WithFrameCount(1) // 强制输出 1 张完整拼图，防止浮点误差多出第 101 帧报错
			)
			.NotifyOnStandardOutput(logger.Raw)
			.NotifyOnStandardError(logger.Raw)
			.CancellableThrough(token)
			.ProcessAsynchronously();
	}
	else
	{
		logger.Info("=== [步骤 2/4] 纯音频文件，跳过视频压缩 ===");
	}

	// 步骤 3: 拆出纯音频 (16kHz 单声道 WAV)
	logger.Info("=== [步骤 3/4] 提取 16kHz 单声道音频 ===");
	var audioFile = Path.Combine(taskOutDir, $"16k.wav");
	await FFMpegArguments
			.FromFileInput(inputFile)
			.OutputToFile(audioFile, overwrite: true, options => options
				.DisableVideo()
				.WithAudioCodec("pcm_s16le")        // 16-bit PCM
				.WithAudioSamplingRate(16000)       // 16kHz
				.WithCustomArgument("-ac 1")        // 单声道
			)
			.NotifyOnStandardOutput(logger.Raw)
			.NotifyOnStandardError(logger.Raw)
			.CancellableThrough(token)
			.ProcessAsynchronously();

	// 步骤 4: 调用 FunClip 识别生成 SRT 字幕
	logger.Info("=== [步骤 4/4] 调用 FunClip 生成 SRT 字幕 ===");
	//var funclipArgs = $"-m G:/llama/models/sensevoice-small-q8.gguf --vad G:/llama/models/fsmn-vad.gguf -a \"{audioFile}\" --srt > \"{id+".srt"}\"";
	//await RunCommandAsync(FunasrCmd, funclipArgs, logger, token);

	string srtPath = Path.Combine(taskOutDir, id + ".srt");
	string batPath = Path.Combine(Path.GetTempPath(), $"run_{Guid.NewGuid():N}.bat");

	// chcp 65001 确保路径中有中文时不会乱码
	string batContent = $"""
	@echo off
	chcp 65001 > nul
	"{FunasrCmd}" -m G:/llama/models/sensevoice-small-q8.gguf --vad G:/llama/models/fsmn-vad.gguf -a  {audioFile} --srt > "{srtPath}"
	""";

	File.WriteAllText(batPath, batContent, new UTF8Encoding(false)); // 无 BOM 的 UTF-8

	await RunCommandAsync(batPath, "", logger, token);

	return new PipelineResult(
		MediaInfo: mediaInfoElement,
		Outputs: new OutputArtifacts
		{
			OutputDirectory = taskOutDir,
			MediaInfoJson = infoPath,
			OverviewVideo = compressedVideoPath,
			ExtractedAudio = audioFile,
			SrtFiles = srtPath,
			StoryboardImage = overviewImagePath,
		}
	);
}

async Task<string> RunCommandAsync(string fileName, string arguments, DualLogger logger, CancellationToken token, bool captureOutput = false)
{
	logger.Info($"执行命令: {fileName} {arguments}");

	var psi = new ProcessStartInfo
	{
		FileName = fileName,
		Arguments = arguments,
		RedirectStandardOutput = true,
		RedirectStandardError = true,
		UseShellExecute = false,
		CreateNoWindow = true,
		StandardOutputEncoding = Encoding.UTF8,
		StandardErrorEncoding = Encoding.UTF8
	};

	using var process = new Process { StartInfo = psi };
	var stdoutBuilder = new StringBuilder();

	process.OutputDataReceived += (_, e) =>
	{
		if (e.Data is null) return;
		if (captureOutput) stdoutBuilder.AppendLine(e.Data);
		else logger.Raw(e.Data);
	};

	process.ErrorDataReceived += (_, e) =>
	{
		if (e.Data is null) return;
		logger.Raw(e.Data);
	};

	process.Start();
	process.BeginOutputReadLine();
	process.BeginErrorReadLine();

	await process.WaitForExitAsync(token);

	if (process.ExitCode != 0)
		throw new Exception($"命令 [{fileName}] 退出异常，ExitCode = {process.ExitCode}");

	return stdoutBuilder.ToString();
}

record PipelineResult(JsonElement MediaInfo, OutputArtifacts Outputs);

