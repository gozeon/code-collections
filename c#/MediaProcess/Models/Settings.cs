using System;
using System.Collections.Generic;
using System.Text;

namespace MediaProcess.Models
{

	internal class Settings
	{
		public string WatchDir { get; set; } = "watch";
		public string WorkDir { get; set; } = "worker";
		public string OutDir { get; set; } = "output";
		public string FfmpegDir { get; set; } = "ffmpeg";
		public string FunasrCmd { get; set; } = "funcli";
	}
}
