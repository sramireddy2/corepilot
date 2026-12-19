# Measures, on the real cores of a Windows machine, whether CorePilot's planned placements
# beat leaving the same jobs to the Windows scheduler and beat a deliberately poor placement.
#
#   powershell -File tools\windows_placement_compare.ps1 [-Reps 3] [-Units 60]
# or, where scripts are not allowed to run, from the project folder:
#   & ([scriptblock]::Create((Get-Content -Raw tools\windows_placement_compare.ps1)))
#
# Under WSL2 the CPUs are virtual, so this is the only way to try a placement on the cores
# of the development laptop. It does not run corepilot: the slots below are what
# `corepilot detect --shape NxT` plans for this laptop when it is described to it (see
# "Testing" in the README), an Intel Core Ultra 7 258V: CPUs 0-3 are performance cores
# under one L3, CPUs 4-7 efficiency cores sharing one L2. For another machine, change them.
#
# Run it plugged in, with energy saver off and nothing else busy: the first lines printed
# say whether that holds. A result taken otherwise says little about the placements.
param([int]$Reps = 3, [int]$Units = 60)

$here = if ($PSScriptRoot) { $PSScriptRoot } else { Join-Path (Get-Location) "tools" }
$tool = [scriptblock]::Create((Get-Content -Raw (Join-Path $here "windows_placement_test.ps1")))
function Conditions {
  $b = Get-CimInstance Win32_Battery
  $saver = try { [Windows.System.Power.PowerManager, Windows.System.Power, ContentType = WindowsRuntime]::EnergySaverStatus } catch { "unknown" }
  $power = if (-not $b) { "no battery" } elseif ($b.BatteryStatus -eq 1) { "on battery, $($b.EstimatedChargeRemaining)%" } else { "plugged in, $($b.EstimatedChargeRemaining)%" }
  "{0}; energy saver {1}; other programs are using {2}% of the CPUs" -f $power, $saver, (Get-CimInstance Win32_Processor).LoadPercentage
}

Conditions
for ($r = 1; $r -le $Reps; $r++) {
  "--- repetition $r"
  "4 jobs at once, 1 thread each"
  & $tool -Slots "0;1;2;3" -Threads 1 -Jobs 16 -Units $Units -Label "  corepilot plan (0;1;2;3)"
  & $tool -Slots "any;any;any;any" -Threads 1 -Jobs 16 -Units $Units -Label "  left to Windows"
  & $tool -Slots "4;5;6;7" -Threads 1 -Jobs 16 -Units $Units -Label "  efficiency cores (4;5;6;7)"
  "2 jobs at once, 4 threads each"
  & $tool -Slots "0-3;4-7" -Threads 4 -Jobs 8 -Units $Units -Label "  corepilot plan (0-3;4-7)"
  & $tool -Slots "any;any" -Threads 4 -Jobs 8 -Units $Units -Label "  left to Windows"
  & $tool -Slots "0,1,4,5;2,3,6,7" -Threads 4 -Jobs 8 -Units $Units -Label "  mixed (0,1,4,5;2,3,6,7)"
  "4 jobs at once, 2 threads each"
  & $tool -Slots "0-1;2-3;4-5;6-7" -Threads 2 -Jobs 12 -Units $Units -Label "  corepilot plan (0-1;2-3;4-5;6-7)"
  & $tool -Slots "any;any;any;any" -Threads 2 -Jobs 12 -Units $Units -Label "  left to Windows"
  & $tool -Slots "0,4;1,5;2,6;3,7" -Threads 2 -Jobs 12 -Units $Units -Label "  mixed (0,4;1,5;2,6;3,7)"
  "8 jobs at once, 1 thread each"
  & $tool -Slots "0;1;2;3;4;5;6;7" -Threads 1 -Jobs 16 -Units $Units -Label "  corepilot plan (one per core)"
  & $tool -Slots "any;any;any;any;any;any;any;any" -Threads 1 -Jobs 16 -Units $Units -Label "  left to Windows"
  "memory-bound, 4 jobs at once, 1 thread each"
  & $tool -Slots "0;1;2;3" -Threads 1 -Jobs 12 -Units $Units -Kind mem -Label "  corepilot plan (0;1;2;3)"
  & $tool -Slots "any;any;any;any" -Threads 1 -Jobs 12 -Units $Units -Kind mem -Label "  left to Windows"
  & $tool -Slots "4;5;6;7" -Threads 1 -Jobs 12 -Units $Units -Kind mem -Label "  efficiency cores (4;5;6;7)"
}
Conditions
