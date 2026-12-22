# superlame-mt Phase 5 regression suite.
# Validates CBR/ABR/VBR across thread counts and both engines:
#   - encode succeeds, output decodes with ZERO errors
#   - duration preserved
#   - single-thread == multi-thread (audio-equivalent)
#   - znver3 engine == sse2 engine (audio-equivalent)
#   - LAME/Xing info tag present in MT output
$ErrorActionPreference = "Continue"
# Repo root holding the built exe + test corpora. Override with SUPERLAME_ROOT.
$Root = if ($env:SUPERLAME_ROOT) { $env:SUPERLAME_ROOT } else { Split-Path -Parent $PSScriptRoot }
$exe = "$Root\build\final\superlame-mt.exe"
$ff  = "$Root\ffmpeg.exe"
$fp  = "$Root\ffprobe.exe"
$work = "$Root\build\regress"
New-Item -ItemType Directory -Force -Path $work | Out-Null

$pass = 0; $fail = 0
function Check($name, $cond) {
    if ($cond) { Write-Host ("  PASS  " + $name) -ForegroundColor Green; $script:pass++ }
    else       { Write-Host ("  FAIL  " + $name) -ForegroundColor Red;   $script:fail++ }
}

# --- Build a small corpus of varied signals ---
Write-Host "=== Building test corpus ===" -ForegroundColor Cyan
$corpus = @{
    "tone"   = "sine=frequency=440:duration=5:sample_rate=44100"
    "sweep"  = "sine=frequency=100:duration=5:sample_rate=44100"  # low tone
    "complex"= "aevalsrc=0.4*sin(220*2*PI*t)+0.3*sin(440*2*PI*t)+0.2*sin(1760*2*PI*t)*sin(3*2*PI*t)+0.1*(random(0)*2-1):d=5:s=44100:c=stereo"
    "noise"  = "anoisesrc=d=5:c=pink:r=44100:a=0.5"
    "mono"   = "sine=frequency=600:duration=5:sample_rate=44100"
}
$wavs = @{}
foreach ($k in $corpus.Keys) {
    $w = "$work\$k.wav"
    $ch = if ($k -eq "mono") { "-ac 1" } else { "-ac 2" }
    & $ff -hide_banner -loglevel error -f lavfi -i $corpus[$k] $ch.Split(' ') -c:a pcm_s16le $w -y 2>$null
    $wavs[$k] = $w
}
Write-Host ("  corpus: " + ($wavs.Keys -join ', '))

# Decode helper -> returns RMS of difference between two mp3s (or 'inf' if identical-after-decode)
function DiffRMS($mp3a, $mp3b) {
    $wa = "$work\_a.wav"; $wb = "$work\_b.wav"
    & $ff -hide_banner -loglevel error -i $mp3a -c:a pcm_s16le $wa -y 2>$null
    & $ff -hide_banner -loglevel error -i $mp3b -c:a pcm_s16le $wb -y 2>$null
    $out = & $ff -hide_banner -i $wa -i $wb -filter_complex "[0:a][1:a]amerge=inputs=2,pan=stereo|c0=c0-c2|c1=c1-c3,astats=metadata=1:reset=0" -f null - 2>&1
    $line = ($out | Select-String "RMS level dB" | Select-Object -First 1).ToString()
    if ($line -match "RMS level dB:\s*(-inf|-?\d+\.?\d*)") { return $matches[1] } else { return "?" }
}
function DecodeErrors($mp3) {
    $e = & $ff -hide_banner -v error -i $mp3 -f null - 2>&1
    return ($e | Where-Object { $_ -ne "" }).Count
}
function Dur($mp3) { return [double](& $fp -hide_banner -loglevel error -show_entries format=duration -of csv=p=0 $mp3 2>$null) }
function FrameCount($mp3) { return [int](& $fp -hide_banner -loglevel error -count_frames -select_streams a:0 -show_entries stream=nb_read_frames -of csv=p=0 $mp3 2>$null) }

# --- Test matrix: modes x settings ---
$modes = @(
    @{n="CBR128"; a=@("-b","128")},
    @{n="CBR320"; a=@("-b","320")},
    @{n="ABR192"; a=@("--abr","192")},
    @{n="VBR2";   a=@("-V","2")},
    @{n="VBR6";   a=@("-V","6")}
)

Write-Host "`n=== A) Validity: every mode x signal MT-encodes & decodes clean ===" -ForegroundColor Cyan
foreach ($sig in "complex","noise","mono") {
    foreach ($m in $modes) {
        $o = "$work\${sig}_$($m.n)_mt.mp3"
        & $exe -t 8 @($m.a) $wavs[$sig] $o 2>$null | Out-Null
        $ok = (Test-Path $o) -and ((DecodeErrors $o) -eq 0) -and ((Dur $o) -gt 4.5)
        Check "$sig / $($m.n): valid + clean decode + duration ok" $ok
    }
}

Write-Host "`n=== B) ST vs MT equivalence (complex signal) ===" -ForegroundColor Cyan
foreach ($m in $modes) {
    $st = "$work\eq_$($m.n)_st.mp3"; $mt = "$work\eq_$($m.n)_mt.mp3"
    & $exe -t 1 @($m.a) $wavs["complex"] $st 2>$null | Out-Null
    & $exe -t 8 @($m.a) $wavs["complex"] $mt 2>$null | Out-Null
    $d = DiffRMS $st $mt
    $val = if ($d -eq "-inf") { -999 } else { [double]$d }
    Check "$($m.n): ST vs MT audio diff <= -40dB (got $d dB)" ($val -le -40)
}

Write-Host "`n=== C) Engine parity: znver3 vs sse2 (single-thread, deterministic) ===" -ForegroundColor Cyan
# Threshold -50dB: engine output must be INAUDIBLY different (signal ~-9dB, so this
# is >40dB below the music). Differences are pure FMA-contraction FP rounding;
# VBR's threshold-sensitive bit allocation amplifies it slightly more than CBR.
foreach ($m in $modes) {
    $zn = "$work\en_$($m.n)_zn.mp3"; $ss = "$work\en_$($m.n)_ss.mp3"
    $env:SUPERLAME_ENGINE = "znver3"; & $exe -t 1 @($m.a) $wavs["complex"] $zn 2>$null | Out-Null
    $env:SUPERLAME_ENGINE = "sse2";   & $exe -t 1 @($m.a) $wavs["complex"] $ss 2>$null | Out-Null
    $env:SUPERLAME_ENGINE = $null
    $d = DiffRMS $zn $ss
    $val = if ($d -eq "-inf") { -999 } else { [double]$d }
    # Also require identical file size = same bit-allocation decisions (no structural drift)
    $sameSize = (Get-Item $zn).Length -eq (Get-Item $ss).Length
    Check "$($m.n): znver3 vs sse2 inaudible (diff $d dB, sameSize=$sameSize)" (($val -le -50) -and $sameSize)
}

Write-Host "`n=== D) LAME/Xing info tag present in MT output ===" -ForegroundColor Cyan
$tagmp3 = "$work\complex_VBR2_mt.mp3"
$bytes = [System.IO.File]::ReadAllBytes($tagmp3)[0..2000]
$str = -join ($bytes | ForEach-Object { [char]$_ })
Check "Info/Xing tag present (LAME tag header)" ($str -match "Xing|Info|LAME")

Write-Host "`n=== E) Sample-count preservation (decoded length matches input) ===" -ForegroundColor Cyan
foreach ($m in @($modes[1], $modes[3])) {  # CBR320, VBR2
    $o = "$work\len_$($m.n).mp3"
    & $exe -t 8 @($m.a) $wavs["complex"] $o 2>$null | Out-Null
    $dur = Dur $o
    Check "$($m.n): duration ~5.0s (got $([math]::Round($dur,3))s)" ([math]::Abs($dur - 5.0) -lt 0.1)
}

Write-Host "`n=== F) Tiny-input MT robustness (flush/overlap regression) ===" -ForegroundColor Cyan
# Inputs holding 1..overlap-1 full MP3 frames used to corrupt the heap in MT
# mode (EncodeFrames' flush accounting went negative). 1152/2304/3456 samples
# cover the MPEG-1 window (overlap 4); 2880 @ 22.05 kHz covers MPEG-2 (overlap 8).
$tinyCases = @(
    @{n="1frame@44k";  rate=44100; samples=1152},
    @{n="2frames@44k"; rate=44100; samples=2304},
    @{n="3frames@44k"; rate=44100; samples=3456},
    @{n="5frames@22k"; rate=22050; samples=2880}
)
foreach ($t in $tinyCases) {
    $w = "$work\tiny_$($t.n).wav"
    & $ff -hide_banner -loglevel error -f lavfi -i "sine=frequency=440:sample_rate=$($t.rate)" `
        -af "atrim=end_sample=$($t.samples)" -ac 2 -c:a pcm_s16le $w -y 2>$null
    $o = "$work\tiny_$($t.n).mp3"
    & $exe --quiet -t 8 $w $o 2>$null | Out-Null
    $ok = ($LASTEXITCODE -eq 0) -and (Test-Path $o) -and ((DecodeErrors $o) -eq 0)
    Check "$($t.n): MT encode of $($t.samples)-sample input succeeds + decodes clean" $ok
}

Write-Host "`n=== G) Non-integer-ratio resample seam integrity ===" -ForegroundColor Cyan
# The chunked r8brain resampler must align every chunk's output grid exactly.
# Misalignment (any non-integer ratio, e.g. 44.1k->48k) shifts whole chunks by
# a sub-sample offset: ~-30 dB RMS vs a reference resample. Fixed builds read
# encoder noise only (~-95 dB on a pure tone at CBR 320).
$tone8 = "$work\tone8s_44k.wav"
& $ff -hide_banner -loglevel error -f lavfi -i "sine=frequency=997:sample_rate=44100:duration=8" `
    -ac 2 -c:a pcm_s16le $tone8 -y 2>$null
$o48   = "$work\seam_48.mp3"
& $exe --quiet -t 8 -b 320 --resample 48 $tone8 $o48 2>$null | Out-Null
$ref48 = "$work\seam_ref48.wav"
& $ff -hide_banner -loglevel error -i $tone8 -af "aresample=48000" -c:a pcm_s16le $ref48 -y 2>$null
$d = DiffRMS $o48 $ref48
$val = if ($d -eq "-inf") { -999 } else { [double]$d }
Check "44.1k->48k MT resample matches reference <= -50dB (got $d dB)" ($val -le -50)

# The bounded converter reads both sample formats directly. Converting a
# 16-bit source to float first must not change either channel or the tail.
$floatInput = "$work\resample-float.wav"
& $ff -v error -y -i $tone8 -c:a pcm_f32le $floatInput
$converted = $LASTEXITCODE -eq 0
foreach ($rate in 48000,22050) {
    $pcmOut = "$work\resample-short.mp3"
    $floatOut = "$work\resample-float.mp3"
    & $exe --quiet -t 4 -V2 --resample $rate $tone8 $pcmOut
    $ok = $LASTEXITCODE -eq 0
    & $exe --quiet -t 4 -V2 --resample $rate $floatInput $floatOut
    Check "short and float resampling match at $rate Hz" ($converted -and $ok -and $LASTEXITCODE -eq 0 -and (Get-FileHash $pcmOut).Hash -eq (Get-FileHash $floatOut).Hash)
}

# A whole block still needs a flush. In ST the last call has zero new
# samples; in MT it carries just the overlap. Check the decoded sample count.
foreach ($rate in 44100,16000) {
    $frames = if ($rate -eq 44100) { 128 * 1152 } else { 128 * 576 }
    $src = "$work\exact-block.wav"
    & $ff -v error -y -f lavfi -i "sine=frequency=811:sample_rate=$rate" -af "atrim=end_sample=$frames" -ac 2 $src
    foreach ($threads in 1,4) {
        $out = "$work\exact-block.mp3"
        $raw = "$work\exact-block.pcm"
        & $exe --quiet -t $threads -b64 --resample $rate $src $out
        $ok = $LASTEXITCODE -eq 0
        & $ff -v error -xerror -y -i $out -f s16le $raw
        Check "exact block flush at $rate Hz t$threads preserves $frames samples" ($ok -and $LASTEXITCODE -eq 0 -and (Get-Item $raw).Length -eq 4 * $frames)
    }
}

# A low bitrate would normally downsample. Forcing MPEG-1 must preserve
# every PCM sample across worker boundaries, including the gapless tail.
foreach ($threads in 1,8) {
    $mp3 = "$work\forced44_t$threads.mp3"; $raw = "$work\forced44_t$threads.pcm"
    $log = & $exe --quiet -b64 --resample 44.1 -t $threads $tone8 $mp3 2>&1
    $encoded = $LASTEXITCODE -eq 0 -and "$log" -notmatch "re-encoding single-threaded"
    & $ff -v error -i $mp3 -f s16le -y $raw 2>$null
    Check "forced 44.1 kHz CBR64 t$threads preserves 352800 stereo samples" `
        ($encoded -and $LASTEXITCODE -eq 0 -and (Get-Item $raw).Length -eq (352800 * 4))
}

Write-Host "`n=== H) Auto-rate decision honors channel count ===" -ForegroundColor Cyan
# LAME keeps mono at 44.1 kHz at CBR 96 but downsamples stereo to 32 kHz; the
# probe must see the real channel count (a defaulted-stereo probe downsampled
# mono files needlessly).
function OutRate($mp3) { return [int](& $fp -hide_banner -loglevel error -show_entries stream=sample_rate -of csv=p=0 $mp3 2>$null) }
$om = "$work\rate_mono96.mp3"; $os = "$work\rate_stereo96.mp3"
& $exe --quiet -t 8 -b 96 $wavs["mono"]    $om 2>$null | Out-Null
& $exe --quiet -t 8 -b 96 $wavs["complex"] $os 2>$null | Out-Null
Check "mono   CBR96 keeps 44100 Hz (got $(OutRate $om))"        ((OutRate $om) -eq 44100)
Check "stereo CBR96 downsamples to 32000 Hz (got $(OutRate $os))" ((OutRate $os) -eq 32000)
$forcedMono = "$work\forced_mono96.mp3"
& $exe --quiet -m m -b96 -t8 $tone8 $forcedMono 2>$null
$encoded = $LASTEXITCODE -eq 0
$channels = & $fp -v error -select_streams a:0 -show_entries stream=channels -of csv=p=0 $forcedMono
Check "forced mono CBR96 keeps 44100 Hz from stereo input" ($encoded -and $channels -eq 1 -and (OutRate $forcedMono) -eq 44100)

Write-Host "`n=== H2) Low-bitrate MT length matches single-thread ===" -ForegroundColor Cyan
# Small MPEG-2/2.5 frames can omit LAME's initial Info tag. The MT seam must not
# consume a real audio frame when that per-worker tag frame is absent. Compare
# exact coded-frame counts: duration tolerances are too loose to catch one frame.
# Affected: 8/16/32/48/56. Controls where the Info tag fits: 24/40/64.
$seamInput = "$work\low_bitrate_seams.wav"
# At 8 kHz one worker block lasts 9.216 seconds. Span multiple blocks.
& $ff -v error -stream_loop 3 -i $wavs["complex"] -c:a pcm_s16le -y $seamInput
if ($LASTEXITCODE -ne 0) { throw "Could not generate low-bitrate seam input" }
foreach ($bitrate in @(8,16,24,32,40,48,56,64)) {
    $st = "$work\len_CBR${bitrate}_st.mp3"
    $mt = "$work\len_CBR${bitrate}_mt.mp3"
    & $exe --quiet -t 1 -b $bitrate $seamInput $st 2>$null | Out-Null
    $stExit = $LASTEXITCODE
    $mtLog = & $exe --quiet -t 8 -b $bitrate $seamInput $mt 2>&1
    $mtExit = $LASTEXITCODE
    $stFrames = if (Test-Path $st) { FrameCount $st } else { 0 }
    $mtFrames = if (Test-Path $mt) { FrameCount $mt } else { 0 }
    $ok = ($stExit -eq 0) -and ($mtExit -eq 0) -and ($stFrames -gt 128) -and ($mtFrames -eq $stFrames) -and ("$mtLog" -notmatch "re-encoding single-threaded")
    Check "CBR$bitrate`: MT frame count matches ST (ST=$stFrames, MT=$mtFrames)" $ok
}

Write-Host "`n=== I) --bench mode (null sink, dual clocks, repeat aggregate) ===" -ForegroundColor Cyan
# FFprobe skips an Info/Xing metadata frame when present, and includes
# audio emitted during flush. Exercise tagged and untagged output.
foreach ($case in @(
    @{rate=8; bitrate=16; version="2.5"; spf=576; threads=1},
    @{rate=24; bitrate=64; version="2"; spf=576; threads=8},
    @{rate=44.1; bitrate=128; version="1"; spf=1152; threads=8}
)) {
    $mp3 = "$work\bench_mpeg$($case.version).mp3"
    $log = (& $exe --verbose --bench -b $case.bitrate --resample $case.rate -t $case.threads $tone8 $mp3 2>&1 | Out-String)
    $encoded = $LASTEXITCODE -eq 0 -and $log -notmatch "re-encoding single-threaded"
    $packets = [int](& $fp -v error -select_streams a:0 -count_packets -show_entries stream=nb_read_packets -of csv=p=0 $mp3)
    $ok = $encoded -and $LASTEXITCODE -eq 0 -and $packets -gt 0 -and $log -match "bench: frames=$packets\b"
    Check "MPEG-$($case.version) reports its frame size and all $packets coded audio packets" `
        ($ok -and $log.Contains("MPEG-$($case.version) Layer III") -and $log.Contains("Frame size: $($case.spf) samples"))
}
# Guardrail under test: every bench line must carry BOTH labeled clocks
# (play/wall + play/cpu) -- never a bare per-core "x" (BENCHPLAN.md).
$benchOut = "$work\bench_none.mp3"
if (Test-Path $benchOut) { Remove-Item $benchOut }
$b1 = (& $exe --bench -b 128 -t 4 $wavs["complex"] 2>&1 | Out-String)
Check "--bench: exit 0, no outfile written" (($LASTEXITCODE -eq 0) -and -not (Test-Path $benchOut))
Check "--bench: line has play/wall + play/cpu + par-eff" `
    (($b1 -match "play/wall=\d+x") -and ($b1 -match "play/cpu=[\d.]+x") -and ($b1 -match "par-eff="))
Check "--bench: stage split present" ($b1 -match "bench: stages\s+read=.*encode.*total=")

$b3 = (& $exe --bench=3 -b 128 -t 4 $wavs["complex"] 2>&1 | Out-String)
Check "--bench=3: aggregate wall[min med mean] + warmup discard" `
    (($b3 -match "wall\[min [\d.]+ med [\d.]+ mean [\d.]+\]") -and ($b3 -match "warmup, discarded"))

# bench-and-keep: giving an outfile must produce the identical bytes to a
# normal encode of the same config.
$bk = "$work\bench_keep.mp3"; $nk = "$work\bench_norm.mp3"
& $exe --quiet --bench -b 128 -t 4 $wavs["complex"] $bk 2>$null | Out-Null
& $exe --quiet -b 128 -t 4 $wavs["complex"] $nk 2>$null | Out-Null
$same = (Get-FileHash $bk -Algorithm SHA256).Hash -eq (Get-FileHash $nk -Algorithm SHA256).Hash
Check "--bench outfile == normal encode (byte-identical)" $same

& $exe --bench=0 -b 128 $wavs["complex"] 2>$null | Out-Null
Check "--bench=0 rejected (exit 1)" ($LASTEXITCODE -eq 1)

# Pipe input: read stage must be labeled n/a (it would time the producer).
$bp = (cmd /c "type `"$($wavs["complex"])`" | `"$exe`" --bench -b 128 -t 4 - 2>&1" | Out-String)
Check "--bench from pipe: read labeled n/a (pipe)" ($bp -match "read=n/a \(pipe\)")

Write-Host "`n=== J) foobar2000 VBR parameters ===" -ForegroundColor Cyan
# Model the converter's two input forms with the same WAV bytes.
$inputWav = $wavs["complex"]
$pipeMp3 = "$work\foobar pipe.mp3"; $fileMp3 = "$work\foobar file.mp3"
cmd /d /c "type `"$inputWav`" | `"$exe`" -V3 -q 4 - `"$pipeMp3`"" 2>$null
$pipeExit = $LASTEXITCODE
& $exe -V3 -q 4 $inputWav $fileMp3 2>$null
Check "auto-thread -V3: pipe and temporary WAV produce the same decodable MP3" `
    ($pipeExit -eq 0 -and $LASTEXITCODE -eq 0 -and (FrameCount $pipeMp3) -gt 0 -and
     (Get-FileHash $pipeMp3).Hash -eq (Get-FileHash $fileMp3).Hash)

$fraction = "$work\fraction.mp3"; $attached = "$work\fraction_attached.mp3"; $integer = "$work\integer.mp3"
$log = cmd /d /c "type `"$inputWav`" | `"$exe`" -V 3.3 -q 4 -m j -t 10 - `"$fraction`" 2>&1"
$fractionOk = $LASTEXITCODE -eq 0 -and "$log" -match 'VBR -V3\.3,'
& $exe '-V3.3' -q 4 -m j -t 10 $inputWav $attached 2>$null
$attachedOk = $LASTEXITCODE -eq 0
& $exe -V3 -q 4 -m j -t 10 $inputWav $integer 2>$null
Check "both forms of -V3.3 preserve the fraction in the encoded stream" `
    ($fractionOk -and $attachedOk -and $LASTEXITCODE -eq 0 -and (FrameCount $fraction) -gt 0 -and
     (Get-FileHash $fraction).Hash -eq (Get-FileHash $attached).Hash -and
     (Get-FileHash $fraction).Hash -ne (Get-FileHash $integer).Hash)

foreach ($bad in 'oops','3.3junk','-1','10','nan','inf') {
    $log = & $exe --bench -V $bad $inputWav 2>&1
    Check "invalid -V '$bad' gives a parameter error" ($LASTEXITCODE -eq 1 -and "$log" -match 'invalid -V quality')
}

Write-Host "=== K) Invalid settings and output protection ===" -ForegroundColor Cyan
$dest = "$work\keep existing.bin"
[IO.File]::WriteAllText($dest, 'existing destination')
$keep = (Get-FileHash $dest).Hash
foreach ($bad in @('-q4x','-q10','-q-1','-tj','-t1.5','-t99999999999','-mjoint','-mx',
                    '-b128k','-b129','--abr 127x','--abr 321','--preset 128oops','--bench=3x',
                    '--resample 44.1junk','--resample 44101','--resample -1','--resample nan',
                    '-V0x1p1','--version --quieet','-b320 --resample 8','-b144 --resample 44.1',
                    '--abr 20 --resample 44.1','--preset 200 --resample 24')) {
    $opts = $bad.Split(' ')
    & $exe @opts $inputWav $dest 2>$null | Out-Null
    Check "reject '$bad' before writing" ($LASTEXITCODE -eq 1 -and (Get-FileHash $dest).Hash -eq $keep)
}
& $exe --quiet -t1 $inputWav $dest "$work\extra.mp3" 2>$null
Check "extra filename leaves the second argument intact" ($LASTEXITCODE -eq 1 -and (Get-FileHash $dest).Hash -eq $keep)

$source = "$work\same.wav"
Copy-Item -LiteralPath $inputWav -Destination $source -Force
$alias = "$work\same-link.wav"
if (Test-Path -LiteralPath $alias) { Remove-Item -LiteralPath $alias }
New-Item -ItemType HardLink -Path $alias -Target $source -ErrorAction Stop | Out-Null
$original = (Get-FileHash $source).Hash
foreach ($out in $source,$alias) {
    & $exe --bench -t1 $source $out 2>$null
    Check "bench-and-keep protects $(Split-Path -Leaf $out)" ($LASTEXITCODE -eq 1 -and (Get-FileHash $source).Hash -eq $original)
}
$mp3copy = "$work\same.mp3"
Copy-Item -LiteralPath $fileMp3 -Destination $mp3copy -Force
$original = (Get-FileHash $mp3copy).Hash
& $exe --quiet --decode $mp3copy $mp3copy 2>$null
Check "decode protects its MP3 input" ($LASTEXITCODE -eq 1 -and (Get-FileHash $mp3copy).Hash -eq $original)

Write-Host "=== L) VBR mapping, cover selection and joined MP3 decoding ===" -ForegroundColor Cyan
$low = "$work\vbr22.wav"
& $ff -v error -i $inputWav -ar 22050 -ac 2 -c:a pcm_s16le -y $low
if ($LASTEXITCODE) { throw "Could not generate VBR input" }
$auto = "$work\mapped.mp3"; $forced = "$work\explicit.mp3"
& $exe --quiet -t1 '-V3.3' $low $auto
$ok = $LASTEXITCODE -eq 0
# LAME 4.1 maps 3.3 to 2.01882339 on 22.05 kHz input (as r6531 did). With this source the
# automatic filter is at Nyquist in both configurations.
& $exe --quiet -t1 '-V2.01882339' --resample 22.05 $low $forced
Check "22.05 kHz automatic V3.3 uses LAME's mapped quality" ($ok -and $LASTEXITCODE -eq 0 -and (Get-FileHash $auto).Hash -eq (Get-FileHash $forced).Hash)
& $exe --quiet -t1 '-V8.75' $low $auto
$ok = $LASTEXITCODE -eq 0
$bytes = [IO.File]::ReadAllBytes($auto)
$lame = [Text.Encoding]::ASCII.GetString($bytes,0,[Math]::Min(512,$bytes.Length)).IndexOf('LAME4.')
Check "22.05 kHz automatic V8.75 keeps LAME's disabled low-pass" ($ok -and $lame -ge 0 -and $bytes[$lame + 10] -eq 0)

$cover = "$work\large-cover.png"
$art = [byte[]]::new(150KB)
[byte[]]$magic = 137,80,78,71,13,10,26,10
$magic.CopyTo($art,0)
[IO.File]::WriteAllBytes($cover,$art)
foreach ($flag in '--id3v1-only','--id3v2-only') {
    & $exe --quiet -t1 --tt title --ti $cover $flag $inputWav $auto
    $ok = $LASTEXITCODE -eq 0
    $bytes = [IO.File]::ReadAllBytes($auto)
    $v2 = [Text.Encoding]::ASCII.GetString($bytes,0,3) -eq 'ID3'
    $v1 = [Text.Encoding]::ASCII.GetString($bytes,$bytes.Length-128,3) -eq 'TAG'
    $hasArt = [Text.Encoding]::ASCII.GetString($bytes).Contains('APIC')
    Check "$flag respected with a 150 KiB cover" ($ok -and $v1 -eq ($flag -eq '--id3v1-only') -and $v2 -eq !$v1 -and $hasArt -eq $v2)
}

$segments = foreach ($fmt in @(@(44100,2),@(22050,1))) {
    $mp = "$work\segment-$($fmt[0]).mp3"
    & $ff -v error -i $inputWav -t 2 -ar $fmt[0] -ac $fmt[1] -c:a libmp3lame -write_xing 0 -id3v2_version 0 -y $mp
    if ($LASTEXITCODE) { throw "Could not generate joined MP3 segment" }
    & $exe --quiet --decode $mp "$mp.wav"
    if ($LASTEXITCODE) { throw "Could not decode individual MP3 segment" }
    @{mp=$mp; rate=$fmt[0]; channels=$fmt[1]; frames=((Get-Item "$mp.wav").Length-44)/(2*$fmt[1])}
}
foreach ($i in 0,1) {
    $first=$segments[$i]; $second=$segments[1-$i]
    $joined="$work\joined.mp3"; $decoded="$work\joined.wav"
    [IO.File]::WriteAllBytes($joined, ([IO.File]::ReadAllBytes($first.mp) + [IO.File]::ReadAllBytes($second.mp)))
    & $exe --quiet --decode $joined $decoded
    $ok = $LASTEXITCODE -eq 0
    $bytes = [IO.File]::ReadAllBytes($decoded)
    $expected = $first.frames + $second.frames * $first.rate / $second.rate
    $actual = ($bytes.Length - 44) / (2 * $first.channels)
    Check "joined MP3 keeps $($first.rate) Hz/$($first.channels) ch and both durations" ($ok -and [BitConverter]::ToInt32($bytes,24) -eq $first.rate -and [BitConverter]::ToInt16($bytes,22) -eq $first.channels -and [Math]::Abs($actual-$expected) -le 1)
}

Write-Host "=== M) Non-finite and out-of-range float input ===" -ForegroundColor Cyan
# LAME 4.1 refuses a float sample that is NaN, infinite, or louder than 4096
# times full scale, but only once encoding reaches it. The reader refuses such
# a file before encoding, so the destination is never touched. (r6531, the
# earlier engine, aborted in psymodel.c on NaN/Inf instead: 0xC0000409.)
function New-FloatWav($path, $bits, $value) {
    $frames = 44100; $bps = $bits / 8
    $ms = New-Object IO.MemoryStream; $bw = New-Object IO.BinaryWriter($ms)
    $bw.Write([Text.Encoding]::ASCII.GetBytes('RIFF')); $bw.Write([int](36 + $frames * 2 * $bps))
    $bw.Write([Text.Encoding]::ASCII.GetBytes('WAVEfmt ')); $bw.Write([int]16)
    $bw.Write([int16]3); $bw.Write([int16]2); $bw.Write([int]44100); $bw.Write([int](44100 * 2 * $bps))
    $bw.Write([int16](2 * $bps)); $bw.Write([int16]$bits)
    $bw.Write([Text.Encoding]::ASCII.GetBytes('data')); $bw.Write([int]($frames * 2 * $bps))
    for ($i = 0; $i -lt $frames; $i++) {
        $s = 0.5 * [Math]::Sin(2 * [Math]::PI * 440 * $i / 44100)
        if ($i -eq 20000) { $s = $value }
        if ($bits -eq 32) { $bw.Write([float]$s); $bw.Write([float]$s) } else { $bw.Write([double]$s); $bw.Write([double]$s) }
    }
    $bw.Flush(); [IO.File]::WriteAllBytes($path, $ms.ToArray()); $bw.Dispose()
}
$dest = "$work\nonfinite-dest.mp3"
foreach ($case in @(@('f32 NaN',32,[double]::NaN), @('f32 +Inf',32,[double]::PositiveInfinity),
                    @('f32 -Inf',32,[double]::NegativeInfinity), @('f32 4097x',32,4097.0),
                    @('f64 NaN',64,[double]::NaN), @('f64 1e300 (overflows float)',64,1e300),
                    @('f64 -5000x',64,-5000.0))) {
    $in = "$work\nonfinite.wav"
    New-FloatWav $in $case[1] $case[2]
    [IO.File]::WriteAllText($dest, 'existing destination')
    $keep = (Get-FileHash $dest).Hash
    $log = & $exe --quiet $in $dest 2>&1
    Check "$($case[0]) is refused with LAME 4.1's message, destination kept" ($LASTEXITCODE -eq 1 -and "$log" -match 'not a number, is infinite, or is more than 4096 times full scale' -and (Get-FileHash $dest).Hash -eq $keep)
}
foreach ($case in @(@('f32 2x full scale',32,2.0), @('f32 exactly 4096x',32,4096.0), @('f64 -4096x',64,-4096.0))) {
    $in = "$work\loud-float.wav"; $out = "$work\loud-float.mp3"
    New-FloatWav $in $case[1] $case[2]
    & $exe --quiet $in $out 2>$null
    Check "$($case[0]) still encodes and decodes clean" ($LASTEXITCODE -eq 0 -and (DecodeErrors $out) -eq 0)
}

Write-Host "=== N) LAME 4.1 encoder ===" -ForegroundColor Cyan
# The encoder is stock LAME 4.1; tests/lame41_parity.ps1 compares its audio
# frames with 4.1's own lame.exe. Every file names the encoder in its LAME tag.
$out = "$work\lame41-tag.mp3"
& $exe --quiet -t1 -b 128 $wavs["tone"] $out
$ok = $LASTEXITCODE -eq 0
$head = [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($out), 0, 1024)
Check "LAME tag names the LAME 4.1 encoder" ($ok -and $head.Contains('LAME4.1 '))
# Bug #516 Variant A (upstream's fix) keeps -q 0..3 distinct for CBR/ABR. The
# earlier Variant B patch clamped them to -q 4, which made these two identical.
$q0 = "$work\cbr-q0.mp3"; $q4 = "$work\cbr-q4.mp3"
& $exe --quiet -t1 -b 128 -q 0 $wavs["complex"] $q0; $ok = $LASTEXITCODE -eq 0
& $exe --quiet -t1 -b 128 -q 4 $wavs["complex"] $q4; $ok = $ok -and $LASTEXITCODE -eq 0
Check "CBR -q 0 is not clamped to -q 4" ($ok -and (Get-FileHash $q0).Hash -ne (Get-FileHash $q4).Hash)

Write-Host "=== O) libmpg123 decoder ===" -ForegroundColor Cyan
# MP3 input and --decode go through libmpg123. 1.33.7 stopped layer III
# dequantization from using uninitialized values, and 1.33.8 stopped it reading
# past its gainpow2 table (bug 396); a crafted MP3 reaches both. --version asks
# the linked library for its version, so this checks what is built in.
$verText = (& $exe --version) -join "`n"
$mpgVer = if ($verText -match 'decoder\s+:\s+libmpg123 (\d+\.\d+\.\d+)') { [version]$Matches[1] } else { $null }
Check "decoder is libmpg123 1.33.8 or newer (got $mpgVer)" ($mpgVer -and $mpgVer -ge [version]'1.33.8')

Write-Host "=== P) CBR bit budget (--no-cbr-keep-bit-budget) ===" -ForegroundColor Cyan
# In CBR, LAME 4.1 makes each later quantization candidate fit in the bits of the
# latest accepted one, so the search drifts toward fewer bits and the frames it
# pays for go out partly as padding. SuperLAME keeps the previous best's bit
# count as the limit, as r6531 and LAME 3.100 did (FLAME's cbr_keep_bit_budget);
# --no-cbr-keep-bit-budget gives stock LAME 4.1's CBR. On this pink noise at
# 128 kbps, r6531 filled 98% of the frames and stock 4.1 fills 76%.
#
# AudioFill: the share of the bits available for audio that the frames spend on
# it: the sum of part2_3_length over all granules, over the bits after each
# frame's header, CRC and side information. MPEG-1 layer III; the first (Info)
# frame is skipped.
function AudioFill($mp3) {
    $b = [IO.File]::ReadAllBytes($mp3)
    $rates = 0,32,40,48,56,64,80,96,112,128,160,192,224,256,320
    $srs = 44100,48000,32000
    $pos = 0; $used = 0L; $avail = 0L; $first = $true
    if ($b.Length -ge 10 -and $b[0] -eq 0x49 -and $b[1] -eq 0x44 -and $b[2] -eq 0x33) {
        $pos = 10 + ([int]$b[6] -shl 21) + ([int]$b[7] -shl 14) + ([int]$b[8] -shl 7) + [int]$b[9]
    }
    while ($pos + 4 -le $b.Length -and $b[$pos] -eq 0xFF -and ($b[$pos+1] -band 0xFE) -eq 0xFA) {
        $h2 = [int]$b[$pos+2]
        $len = [int][math]::Floor(144000 * $rates[$h2 -shr 4] / $srs[($h2 -shr 2) -band 3]) + (($h2 -shr 1) -band 1)
        $nch = if (([int]$b[$pos+3] -shr 6) -eq 3) { 1 } else { 2 }
        $start = $pos + 4 + 2 * (1 - ([int]$b[$pos+1] -band 1))
        if (-not $first) {
            $bit = 9 + $(if ($nch -eq 1) { 5 } else { 3 }) + 4 * $nch
            for ($g = 0; $g -lt 2 * $nch; $g++) {
                $i = $start + ($bit -shr 3)
                $v = ([int]$b[$i] -shl 16) + ([int]$b[$i+1] -shl 8) + [int]$b[$i+2]
                $used += ($v -shr (12 - ($bit -band 7))) -band 0xFFF
                $bit += 59
            }
            $avail += 8L * ($pos + $len - $start - (17 + 15 * ($nch - 1)))
        }
        $first = $false
        $pos += $len
    }
    return $used / $avail
}
$cbrKeep = "$work\cbr-keep.mp3"; $cbrStock = "$work\cbr-stock.mp3"; $cbrKeepMt = "$work\cbr-keep-mt.mp3"
& $exe --quiet -t1 -b 128 $wavs["noise"] $cbrKeep; $ok = $LASTEXITCODE -eq 0
& $exe --quiet -t1 -b 128 --no-cbr-keep-bit-budget $wavs["noise"] $cbrStock; $ok = $ok -and $LASTEXITCODE -eq 0
& $exe --quiet -t4 -b 128 $wavs["noise"] $cbrKeepMt; $ok = $ok -and $LASTEXITCODE -eq 0
$fillKeep = if ($ok) { AudioFill $cbrKeep } else { 0 }
$fillStock = if ($ok) { AudioFill $cbrStock } else { 0 }
$fillKeepMt = if ($ok) { AudioFill $cbrKeepMt } else { 0 }
Check ("CBR spends its bits by default (fill {0:P1}, stock 4.1 {1:P1})" -f $fillKeep, $fillStock) ($ok -and $fillKeep -ge 0.95)
Check "--no-cbr-keep-bit-budget gives stock 4.1's padded CBR" ($ok -and $fillStock -le $fillKeep - 0.10)
# Every worker, and the encoder that repairs seams, must get the setting.
Check ("multithreaded encodes apply it too (fill {0:P1})" -f $fillKeepMt) ($ok -and $fillKeepMt -ge 0.95)
# The limit only exists in the CBR loop: VBR and ABR encodes do not change.
$same = $true
foreach ($m in @(@("-V", "2"), @("--abr", "160"))) {
    $x = "$work\keep-on.mp3"; $y = "$work\keep-off.mp3"
    & $exe --quiet -t1 @m $wavs["noise"] $x; $same = $same -and $LASTEXITCODE -eq 0
    & $exe --quiet -t1 @m --no-cbr-keep-bit-budget $wavs["noise"] $y; $same = $same -and $LASTEXITCODE -eq 0
    $same = $same -and (Get-FileHash $x).Hash -eq (Get-FileHash $y).Hash
}
Check "VBR and ABR are unchanged by the switch" $same

# Large-file containers must deliver exactly the same samples as RIFF.
foreach ($codec in 'pcm_s16le','pcm_s24le','pcm_f32le') {
    $plain = "$work\base-$codec.wav"
    & $ff -v error -y -f lavfi -i 'sine=frequency=997:duration=1:sample_rate=44100' -ac 2 -c:a $codec $plain
    & $exe --quiet -t 1 $plain "$work\base.mp3"
    $baseOK = $LASTEXITCODE -eq 0
    foreach ($kind in 'w64','rf64','bw64') {
        $file = "$work\input.$kind"
        if ($kind -eq 'w64') { & $ff -v error -y -i $plain -c:a copy -f w64 $file }
        else { & $ff -v error -y -i $plain -c:a copy -rf64 always -f wav $file }
        $made = $LASTEXITCODE -eq 0
        $bytes = [IO.File]::ReadAllBytes($file)
        if ($kind -eq 'bw64') {
            [Text.Encoding]::ASCII.GetBytes('BW64').CopyTo($bytes,0)
            [IO.File]::WriteAllBytes($file,$bytes)
        }
        & $exe --quiet -t 1 $file "$work\large.mp3" 2>$null
        Check "$kind $codec matches RIFF" ($made -and $baseOK -and $LASTEXITCODE -eq 0 -and (Get-FileHash "$work\large.mp3").Hash -eq (Get-FileHash "$work\base.mp3").Hash)
    }
}
# Reject a forged Wave64 GUID, a chunk shorter than its own header, and
# missing or inconsistent ds64 lengths even if the audio itself is intact.
foreach ($case in @(@('w64',28,0),@('w64',56,23),@('rf64',12,0),@('rf64',44,1),@('rf64',35,255))) {
    $bytes = [IO.File]::ReadAllBytes("$work\input.$($case[0])")
    $bytes[$case[1]] = $case[2]
    [IO.File]::WriteAllBytes("$work\bad-size.bin",$bytes)
    & $exe --quiet "$work\bad-size.bin" "$work\bad-size.mp3" 2>$null
    Check "reject invalid $($case[0]) field at offset $($case[1])" ($LASTEXITCODE -eq 1)
}
foreach ($file in $plain,"$work\input.w64","$work\input.rf64","$work\input.bw64","$work\base.mp3") {
    $bytes = [IO.File]::ReadAllBytes($file)
    [IO.File]::WriteAllBytes("$work\short.bin",$bytes[0..([int]($bytes.Length/2)-1)])
    $opts = @(if ($file.EndsWith('.mp3')) { '--decode' })
    $dest = "$work\preserve.bin"
    [IO.File]::WriteAllText($dest,'keep')
    & $exe --quiet @opts "$work\short.bin" $dest 2>$null
    Check "truncated $(Split-Path $file -Leaf) preserves destination" ($LASTEXITCODE -eq 1 -and [IO.File]::ReadAllText($dest) -eq 'keep')
}
foreach ($hz in 8000,22050,44100) {
    $kb = if ($hz -eq 8000) { 64 } elseif ($hz -eq 22050) { 160 } else { 192 }
    & $ff -v error -y -f lavfi -i "sine=duration=1:sample_rate=$hz" "$work\mono-rate.wav"
    foreach ($option in @('', '-v')) {
        $flags = @(if ($option) { $option })
        $log = (& $exe @flags "$work\mono-rate.wav" "$work\mono-rate.mp3" 2>&1 | Out-String)
        $actual = & $fp -v error -show_entries stream=channels,bit_rate -of csv=p=0 "$work\mono-rate.mp3"
        Check "$hz Hz $option reports encoded mono and CBR rate" ($log -match "kHz mono.*CBR $kb kbps" -and $actual -eq "1,$($kb*1000)")
    }
}

# The FLAC decoder skips a frame it cannot decode. Losing audio that way must
# stop the encode, whichever worker meets the damage. 128 frames of 4608
# samples split evenly over 8 workers: frame 64 starts worker 4's range and
# frame 70 is inside it.
Write-Host "=== Q) Damaged and truncated FLAC input ===" -ForegroundColor Cyan
$flac = "$work\whole.flac"
& $ff -v error -y -f lavfi -i "anoisesrc=r=44100:a=0.3:seed=1" -af "atrim=end_sample=589824" -ac 2 -c:a flac -frame_size 4608 $flac
$whole = [IO.File]::ReadAllBytes($flac)
$packets = @(& $fp -v error -show_entries packet=pos,size -of csv=p=0 $flac | ForEach-Object { ,[int[]]($_.TrimEnd(',') -split ',') })
Check "FLAC fixture has 128 frames" ($packets.Count -eq 128)
# size,pos in ffprobe's field order. The frame header is the first 6+ bytes.
function FrameByte($n, $what) { if ($what -eq 'header') { $packets[$n][1] + 2 } else { $packets[$n][1] + [int]($packets[$n][0] / 2) } }
function UnknownLength([byte[]]$b) { $c = $b.Clone(); $c[21] = $c[21] -band 0xF0; 22..25 | ForEach-Object { $c[$_] = 0 }; return ,$c }
$flacIn = "$work\flac-case.flac"; $flacOut = "$work\flac-case.mp3"
function RefusesFlac([byte[]]$b, $threads) {
    [IO.File]::WriteAllBytes($flacIn, $b)
    [IO.File]::WriteAllText($flacOut, 'keep')
    $log = (& $exe --quiet -t $threads -V2 $flacIn $flacOut 2>&1 | Out-String)
    return ($LASTEXITCODE -eq 1 -and $log -match 'FLAC:.*(incomplete|damaged)' -and $log -notmatch 'warning' -and [IO.File]::ReadAllText($flacOut) -eq 'keep')
}
function EncodesFlac([byte[]]$b, $threads, $hash) {
    [IO.File]::WriteAllBytes($flacIn, $b)
    $log = (& $exe --quiet -t $threads -V2 $flacIn $flacOut 2>&1 | Out-String)
    return ($LASTEXITCODE -eq 0 -and -not $log.Trim() -and (Get-FileHash $flacOut).Hash -eq $hash)
}
$cut = [byte[]]$whole[0..([int]($whole.Length * 0.6))]
# An ID3v1 tag after the last frame, and stray bytes between two frames, lose no audio.
$tagged = [byte[]]($whole + [Text.Encoding]::ASCII.GetBytes('TAG'.PadRight(128)))
$at = $packets[70][1]
$stray = [byte[]]($whole[0..($at-1)] + (,[byte]0x55 * 40) + $whole[$at..($whole.Length-1)])
foreach ($threads in 1,8) {
    & $exe --quiet -t $threads -V2 $flac $flacOut
    $hash = (Get-FileHash $flacOut).Hash
    foreach ($n in 64,70) { foreach ($what in 'body','header') {
        $bad = $whole.Clone(); $i = FrameByte $n $what; $bad[$i] = $bad[$i] -bxor 0x10
        Check "FLAC frame $n $what damage is refused, t$threads" (RefusesFlac $bad $threads)
        if ($threads -eq 1) { Check "FLAC frame $n $what damage is refused, unknown length" (RefusesFlac (UnknownLength $bad) 1) }
    } }
    Check "truncated FLAC is refused, t$threads" (RefusesFlac $cut $threads)
    if ($threads -eq 1) { Check "truncated FLAC is refused, unknown length" (RefusesFlac (UnknownLength $cut) 1) }
    Check "FLAC with a trailing ID3v1 tag encodes in full, t$threads" (EncodesFlac $tagged $threads $hash)
    Check "FLAC of unknown length with a trailing tag encodes in full, t$threads" (EncodesFlac (UnknownLength $tagged) $threads $hash)
    Check "FLAC with stray bytes between frames encodes in full, t$threads" (EncodesFlac $stray $threads $hash)
}

# Cutting or joining FLAC files without re-encoding keeps the old frame numbers,
# which seeking relies on. Workers must still read the stream in file order.
$first = $packets[0][1]
$cutmid = [byte[]]($whole[0..($first-1)] + $whole[$packets[19][1]..($whole.Length-1)])
# With the old total left in place, the file claims audio it does not hold.
foreach ($threads in 1,3,8) { Check "cut FLAC with its old length is refused, t$threads" (RefusesFlac $cutmid $threads) }
0x00,0x07,0xAA,0x00 | ForEach-Object -Begin { $i = 22 } -Process { $cutmid[$i++] = $_ }   # 109 frames, 502272 samples
$joined = [byte[]]($whole + $whole[$first..($whole.Length-1)])                            # total still says 128 frames
foreach ($case in @(@('cut',$cutmid,502272),@('joined',$joined,1179648))) {
    [IO.File]::WriteAllBytes($flacIn, $case[1])
    & $ff -v error -y -i $flacIn -c:a pcm_s24le "$work\flac-ref.wav"
    & $ff -v error -y -i $flacIn -f s16le "$work\flac-ref.pcm"
    Check "$($case[0]) FLAC fixture holds $($case[2]) samples" ((Get-Item "$work\flac-ref.pcm").Length -eq 4 * $case[2])
    foreach ($threads in 1,3,8) {
        & $exe --quiet -t $threads -V2 "$work\flac-ref.wav" $flacOut
        $hash = (Get-FileHash $flacOut).Hash
        Check "$($case[0]) FLAC matches its WAV decode, t$threads" (EncodesFlac $case[1] $threads $hash)
    }
}

Write-Host "`n=== R) AIFF truncation, resampler -t parity, and --decode to stdout ===" -ForegroundColor Cyan
$aiff16 = "$work\ref16.aiff"; $aiff24 = "$work\ref24.aiff"
& $ff -v error -y -f lavfi -i "sine=frequency=440:duration=2:sample_rate=44100" -ac 2 -c:a pcm_s16be $aiff16
& $ff -v error -y -f lavfi -i "sine=frequency=440:duration=2:sample_rate=44100" -ac 2 -c:a pcm_s24be $aiff24
& $exe --quiet -V2 $aiff16 "$work\aiff16.mp3"
Check "16-bit AIFF encodes cleanly" ($LASTEXITCODE -eq 0 -and (DecodeErrors "$work\aiff16.mp3") -eq 0)
& $exe --quiet -V2 $aiff24 "$work\aiff24.mp3"
Check "24-bit AIFF encodes cleanly" ($LASTEXITCODE -eq 0 -and (DecodeErrors "$work\aiff24.mp3") -eq 0)
$aiffBytes = [IO.File]::ReadAllBytes($aiff16)
[IO.File]::WriteAllBytes("$work\trunc.aiff", [byte[]]$aiffBytes[0..($aiffBytes.Length - 1001)])
[IO.File]::WriteAllText("$work\trunc-aiff.mp3", 'keep')
$aiffLog = (& $exe --quiet -V2 "$work\trunc.aiff" "$work\trunc-aiff.mp3" 2>&1 | Out-String)
Check "truncated AIFF is refused before writing" ($LASTEXITCODE -eq 1 -and $aiffLog -match 'truncated or invalid AIFF' -and [IO.File]::ReadAllText("$work\trunc-aiff.mp3") -eq 'keep')
& $exe --quiet -t 1 -V2 --resample 48 $wavs["complex"] "$work\resamp_t1.mp3"
& $exe --quiet -t 8 -V2 --resample 48 $wavs["complex"] "$work\resamp_t8.mp3"
$rdiff = DiffRMS "$work\resamp_t1.mp3" "$work\resamp_t8.mp3"
Check "44.1k->48k resample -t 1 vs -t 8 matches <= -40dB (got $rdiff dB)" ($rdiff -eq "-inf" -or ([double]$rdiff -le -40.0))
& $exe --quiet --decode "$work\aiff16.mp3" "$work\dec_file.wav"
$decFileOk = ($LASTEXITCODE -eq 0)
cmd /c "`"$exe`" --quiet --decode `"$work\aiff16.mp3`" - > `"$work\dec_stdout.wav`" 2>nul"
$decPipeOk = ($LASTEXITCODE -eq 0) -and ((Get-FileHash "$work\dec_file.wav").Hash -eq (Get-FileHash "$work\dec_stdout.wav").Hash)
Check "--decode to stdout matches file output byte-for-byte" ($decFileOk -and $decPipeOk)

Write-Host "`n========================================" -ForegroundColor Cyan
Write-Host ("RESULT: $pass passed, $fail failed") -ForegroundColor $(if ($fail -eq 0) {"Green"} else {"Red"})
exit $fail
