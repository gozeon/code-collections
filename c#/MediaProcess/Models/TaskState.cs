using System;
using System.Collections.Generic;
using System.Text;
using System.Text.Json;

namespace MediaProcess.Models
{
	internal class TaskState
	{
		public string? Id { get; set; }
		public string File { get; set; } = string.Empty;
		public DateTime? CreatedAt { get; set; }
		public DateTime? StartedAt { get; set; }
		public DateTime? CompletedAt { get; set; }
		public double? DurationSeconds { get; set; }
		public string? LogFile { get; set; }
		public JsonElement? MediaInfo { get; set; }
		public OutputArtifacts? Outputs { get; set; }
	}
}
