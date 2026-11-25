using System;
using System.Collections.Generic;
using System.Text;

namespace MediaProcess
{
	internal class DualLogger : IDisposable
	{
		private readonly StreamWriter _writer;
		private readonly string _tag;
		private readonly Lock _lock = new();

		public DualLogger(string logFilePath, string tag)
		{
			_tag = tag;
			_writer = new StreamWriter(logFilePath, append: true, Encoding.UTF8) { AutoFlush = true };
		}

		public void Info(string message)
		{
			var line = $"[{DateTime.Now:yyyy-MM-dd HH:mm:ss}] [{_tag}] {message}";
			WriteLineBoth(line);
		}

		public void Raw(string line)
		{
			WriteLineBoth($"  | {line}");
		}

		private void WriteLineBoth(string text)
		{
			lock (_lock)
			{
				Console.WriteLine(text);
				_writer.WriteLine(text);
			}
		}

		public void Dispose() => _writer.Dispose();
	}
}
