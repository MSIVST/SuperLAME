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
# r6531 maps 3.3 to 2.01882339 on 22.05 kHz input. With this source the
# automatic filter is at Nyquist in both configurations.
& $exe --quiet -t1 '-V2.01882339' --resample 22.05 $low $forced
Check "22.05 kHz automatic V3.3 uses LAME's mapped quality" ($ok -and $LASTEXITCODE -eq 0 -and (Get-FileHash $auto).Hash -eq (Get-FileHash $forced).Hash)
& $exe --quiet -t1 '-V8.75' $low $auto
$ok = $LASTEXITCODE -eq 0
$bytes = [IO.File]::ReadAllBytes($auto)
$lame = [Text.Encoding]::ASCII.GetString($bytes,0,[Math]::Min(512,$bytes.Length)).IndexOf('LAME3.')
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

Write-Host "`n========================================" -ForegroundColor Cyan
Write-Host ("RESULT: $pass passed, $fail failed") -ForegroundColor $(if ($fail -eq 0) {"Green"} else {"Red"})
exit $fail
