# SQAM corpus test: the EBU Sound Quality Assessment Material is the standard
# codec-stress reference set (transients, dynamics, solo instruments). Decode
# each FLAC, encode at full -t0 across modes, and flag any repacker desync.
# Runs against BOTH the fixed and the proven-buggy binary so we can see whether
# this corpus discriminates them (= real coverage for the fix).
param([ValidateSet("fixed","buggy","both")][string]$which = "fixed")
$ErrorActionPreference = "Continue"
# Repo root holding the built exe + test corpora. Override with SUPERLAME_ROOT.
$Root = if ($env:SUPERLAME_ROOT) { $env:SUPERLAME_ROOT } else { Split-Path -Parent $PSScriptRoot }
$ff    = "$Root\ffmpeg.exe"
$fp    = "$Root\ffprobe.exe"
$fixed = "$Root\build\final\superlame-mt.exe"
$buggy = "$Root\build\prefix-build\superlame-prefix.exe"
$sqam  = "$Root\SQAM"
$work  = "$Root\build\sqam"
New-Item -ItemType Directory -Force -Path $work | Out-Null

$modes = @(@("-V0"),@("-V2"),@("-b","320"),@("-b","128"),@("--abr","192"))
# Note: the unary comma forces an array-of-arrays even for a single entry
# (PowerShell otherwise flattens @(@(...)) into a flat array).
if ($which -eq "both") { $bins = @( ,@("fixed",$fixed) ) + @( ,@("buggy",$buggy) ) }
elseif ($which -eq "buggy") { $bins = @( ,@("buggy",$buggy) ) }
else { $bins = @( ,@("fixed",$fixed) ) }
foreach ($tool in @($ff,$fp) + @($bins | ForEach-Object { $_[1] })) {
    if (-not (Test-Path -LiteralPath $tool -PathType Leaf)) { Write-Error "Missing tool: $tool"; exit 1 }
}

$flacs = Get-ChildItem "$sqam\*.flac" | Sort-Object Name
if (-not $flacs) { Write-Error "No SQAM tracks found in $sqam"; exit 1 }
Write-Host ("SQAM test: {0} tracks x {1} modes x {2} binary(ies)`n" -f $flacs.Count, $modes.Count, $bins.Count)

$results = @{}
foreach ($b in $bins) { $results[$b[0]] = @{ total=0; failed=0; desync=0; cases=@(); lengthMismatch=0; lengthCases=@() } }
$decodeFailures = 0

foreach ($flac in $flacs) {
    $wav = "$work\cur.wav"
    & $ff -hide_banner -loglevel error -i $flac.FullName -c:a pcm_s16le $wav -y 2>$null
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path $wav)) {
        $decodeFailures++
        Write-Host "  decode failed: $($flac.Name)"
        continue
    }
    foreach ($b in $bins) {
        $bname = $b[0]; $bexe = $b[1]
        foreach ($m in $modes) {
            $results[$bname].total++
            $margs = @($m) + @("-t16", $wav, "$work\out.mp3", "--quiet")
            $err = & $bexe @margs 2>&1
            if ($LASTEXITCODE -ne 0) {
                $results[$bname].failed++
                Write-Host ("  [{0}] encode failed: {1} {2}" -f $bname,$flac.Name,($m -join ' ')) -ForegroundColor Red
            }
            if ("$err" -match "re-encoding single-threaded") {
                $results[$bname].desync++
                $lbl = "$($flac.Name) $($m -join ' ')"
                $results[$bname].cases += $lbl
                Copy-Item $wav "$work\FAIL_$($bname)_$($flac.BaseName)_$(($m -join '') -replace '[^a-zA-Z0-9]','').wav" -Force
                Write-Host ("  [{0}] DESYNC: {1}" -f $bname, $lbl) -ForegroundColor Red
            }
        }
    }
    Write-Host ("  done {0}" -f $flac.Name) -ForegroundColor DarkGray
}

# The no-Info-frame correction has a distinct retry path: if reservoir packing
# rejects a frame, re-encoded packets are continuation output and must use the
# normal overlap after the seam advances. These corpus/bitrate pairs cover both
# retry-before-advance and retry-after-advance length behavior.
Write-Host "`nSQAM low-bitrate retry length gate" -ForegroundColor Cyan
$lengthCases = @(
    @{track="10"; bitrate=48},
    @{track="17"; bitrate=56},
    @{track="20"; bitrate=8},
    @{track="20"; bitrate=16},
    @{track="28"; bitrate=56},
    @{track="43"; bitrate=16},
    @{track="53"; bitrate=32},
    @{track="53"; bitrate=48}
)
foreach ($c in $lengthCases) {
    $source = "$sqam\$($c.track).flac"
    foreach ($b in $bins) {
        $bname = $b[0]; $bexe = $b[1]
        $st = "$work\length_st.mp3"; $mt = "$work\length_mt.mp3"
        & $bexe --quiet -b $c.bitrate -t 1  $source $st 2>$null | Out-Null
        $stExit = $LASTEXITCODE
        $mtErr = & $bexe --quiet -b $c.bitrate -t 16 $source $mt 2>&1
        $mtExit = $LASTEXITCODE
        $stFrames = if (($stExit -eq 0) -and (Test-Path $st)) { [int](& $fp -v error -count_frames -select_streams a:0 -show_entries stream=nb_read_frames -of csv=p=0 $st) } else { 0 }
        $mtFrames = if (($mtExit -eq 0) -and (Test-Path $mt)) { [int](& $fp -v error -count_frames -select_streams a:0 -show_entries stream=nb_read_frames -of csv=p=0 $mt) } else { 0 }
        $ok = ($stFrames -gt 0) -and ($mtFrames -eq $stFrames) -and ("$mtErr" -notmatch "re-encoding single-threaded")
        if (-not $ok) {
            $results[$bname].lengthMismatch++
            $results[$bname].lengthCases += "SQAM $($c.track) CBR$($c.bitrate): ST=$stFrames MT=$mtFrames"
        }
        Write-Host ("  [{0}] SQAM {1} CBR{2}: ST={3} MT={4} {5}" -f $bname,$c.track,$c.bitrate,$stFrames,$mtFrames,$(if($ok){"PASS"}else{"FAIL"})) -ForegroundColor $(if($ok){"DarkGray"}else{"Red"})
    }
}

Write-Host "`n===== SQAM RESULTS ====="
foreach ($b in $bins) {
    $r = $results[$b[0]]
    Write-Host ("{0,-6}: {1} encodes, {2} desyncs, {3} encode failures, {4} decode failures" -f $b[0], $r.total, $r.desync, $r.failed, $decodeFailures)
    if ($r.desync -gt 0) { $r.cases | ForEach-Object { Write-Host "    $_" } }
    Write-Host ("        low-bitrate length mismatches: {0}" -f $r.lengthMismatch) -ForegroundColor $(if($r.lengthMismatch -eq 0){"Green"}else{"Red"})
    if ($r.lengthMismatch -gt 0) { $r.lengthCases | ForEach-Object { Write-Host "    $_" } }
}

# In comparison mode the buggy binary is a control. Gate the candidate.
$gate = if ($which -eq "buggy") { $results["buggy"] } else { $results["fixed"] }
exit [int](($decodeFailures + $gate.failed + $gate.desync + $gate.lengthMismatch) -gt 0)
