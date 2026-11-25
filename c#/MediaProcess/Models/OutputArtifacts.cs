using System;
using System.Collections.Generic;
using System.Text;

namespace MediaProcess.Models
{
	internal class OutputArtifacts
	{
		public string OutputDirectory { get; set; } = string.Empty;
		public string MediaInfoJson { get; set; } = string.Empty;
		public string? OverviewVideo { get; set; }
		public string? StoryboardImage { get; set; }
		public string ExtractedAudio { get; set; } = string.Empty;
		public string SrtFiles { get; set; } = string.Empty;
	}
}
