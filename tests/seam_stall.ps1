# Seam-repair stall test.
# In SuperFast MT the repacker splices each worker's block onto the stream. When
# a block's frames need more bit-reservoir bytes than the stream holds, the block
# is re-encoded. That repair must not stop the dispatcher from feeding the other
# workers: while it is held up, every worker that finishes its block sits idle.
# On a real album at full thread count, the time seam repair holds up dispatch
# must stay under 5% of the encode's wall time.
# Outputs with repaired seams must also be sound: zero decode errors, the same
# frame count as a single-threaded encode and as little error against the
# source, overall and around every seam, legal block switching across every
# seam, no single-threaded fallback, and the same bytes on every run (the
# output must not depend on thread timing).
# Real music is needed: steady synthetic signals never fail a seam. This album
# needs about 25 re-encodes across the two settings below.
$ErrorActionPreference = "Continue"
# Repo root holding the built exe + test corpora. Override with SUPERLAME_ROOT.
$Root = if ($env:SUPERLAME_ROOT) { $env:SUPERLAME_ROOT } else { Split-Path -Parent $PSScriptRoot }
$exe   = "$Root\build\final\superlame-mt.exe"
$ff    = "$Root\ffmpeg.exe"
$fp    = "$Root\ffprobe.exe"
$album = if ($env:SUPERLAME_STALL_INPUT) { $env:SUPERLAME_STALL_INPUT } else { "$Root\ALBUMS_WAV\American Head Charge - The Feeding.wav" }
$work  = "$Root\build\seamstall"
$threads = [Environment]::ProcessorCount
$maxWaitPct = 5.0
$maxExcess  = 8.0   # dB, worst window against single-threaded (see WorstWindowExcess)
New-Item -ItemType Directory -Force -Path $work | Out-Null
if (-not (Test-Path -LiteralPath $album)) { Write-Error "Test input not found: $album"; exit 1 }

$pass = 0; $fail = 0
function Check($name, $cond) {
    if ($cond) { Write-Host ("  PASS  " + $name) -ForegroundColor Green; $script:pass++ }
    else       { Write-Host ("  FAIL  " + $name) -ForegroundColor Red;   $script:fail++ }
}
function DecodeErrors($mp3) {
    $e = & $ff -hide_banner -v error -i $mp3 -f null - 2>&1
    return ($e | Where-Object { $_ -ne "" }).Count
}
# RMS (dB) of the difference between two decoded inputs, over both channels.
function DiffRMS($a, $b) {
    $out = & $ff -hide_banner -i $a -i $b -filter_complex "[0:a][1:a]amerge=inputs=2,pan=stereo|c0=c0-c2|c1=c1-c3,astats=metadata=1:reset=0" -f null - 2>&1
    $line = $out | Select-String "RMS level dB" | Select-Object -Last 1   # the Overall section
    if ($line -and ($line.ToString() -match "RMS level dB:\s*(-inf|-?\d+\.?\d*)")) { return $matches[1] } else { return "?" }
}
# Block switching (ISO 11172-3): in each channel a granule's window must carry
# on from the one before it. NORMAL or STOP is followed by NORMAL or START,
# START by SHORT, and SHORT by SHORT or STOP. LAME always switches this way; a
# seam spliced from two encoders need not. Returns how many granules break the
# rule (MPEG-1 layer III; -1 for any other frame) and puts the first one's frame
# in $script:firstIllegal (counted from 0 after the Info frame).
function IllegalBlockSwitches($mp3) {
    $b = [IO.File]::ReadAllBytes($mp3)
    $rates = 0,32,40,48,56,64,80,96,112,128,160,192,224,256,320
    $srs = 44100,48000,32000
    $follows = 3, 4, 12, 3   # bit t set: type t may follow (NORMAL, START, SHORT, STOP)
    $pos = 0; $frame = -1; $bad = 0; $last = @(0, 0); $script:firstIllegal = -1
    if ($b.Length -ge 10 -and $b[0] -eq 0x49 -and $b[1] -eq 0x44 -and $b[2] -eq 0x33) {
        $pos = 10 + ([int]$b[6] -shl 21) + ([int]$b[7] -shl 14) + ([int]$b[8] -shl 7) + [int]$b[9]
    }
    while ($pos + 4 -le $b.Length -and $b[$pos] -eq 0xFF -and ($b[$pos+1] -band 0xE0) -eq 0xE0) {
        if (($b[$pos+1] -band 0x1E) -ne 0x1A) { return -1 }
        $h2 = [int]$b[$pos+2]
        $len = [int][math]::Floor(144000 * $rates[$h2 -shr 4] / $srs[($h2 -shr 2) -band 3]) + (($h2 -shr 1) -band 1)
        $nch = if (([int]$b[$pos+3] -shr 6) -eq 3) { 1 } else { 2 }
        $start = $pos + 4 + 2 * (1 - ([int]$b[$pos+1] -band 1))
        if ($frame -ge 0) {
            for ($g = 0; $g -lt 2; $g++) {
                for ($c = 0; $c -lt $nch; $c++) {
                    # window_switching_flag and block_type follow part2_3_length,
                    # big_values, global_gain and scalefac_compress (33 bits).
                    $bit = 9 + $(if ($nch -eq 1) { 5 } else { 3 }) + 4 * $nch + ($g * $nch + $c) * 59 + 33
                    $i = $start + ($bit -shr 3)
                    $v = ((([int]$b[$i] -shl 8) + [int]$b[$i+1]) -shr (13 - ($bit -band 7))) -band 7
                    $t = if ($v -band 4) { $v -band 3 } else { 0 }
                    if (-not (($follows[$last[$c]] -shr $t) -band 1)) {
                        $bad++
                        if ($script:firstIllegal -lt 0) { $script:firstIllegal = $frame }
                    }
                    $last[$c] = $t
                }
            }
        }
        $frame++
        $pos += $len
    }
    return $bad
}
# How much further from the source an MT encode is than the single-threaded
# one in its worst 2304-sample window: 10*log10 of the ratio of their error
# powers, each with a -60 dBFS floor so that quiet passages do not count.
# Ordinary seams on this album reach 6 dB; a seam that splices the wrong block
# type reached 10, and one that splices in the re-encoder's dummy signal 30.
# Returns the excess in dB and the frame where the window starts.
function WorstWindowExcess($mt, $st, $src) {
    $e = foreach ($mp3 in $mt, $st) {
        Push-Location $work
        Remove-Item windows.txt -ErrorAction SilentlyContinue
        & $ff -hide_banner -v error -i $mp3 -i $src -filter_complex "[0:a][1:a]amerge=inputs=2,pan=stereo|c0=c0-c2|c1=c1-c3,asetnsamples=n=2304:p=0,astats=metadata=1:reset=1,ametadata=mode=print:key=lavfi.astats.Overall.RMS_level:file=windows.txt" -f null - 2>$null
        Pop-Location
        $db = if (Test-Path "$work\windows.txt") { foreach ($l in [IO.File]::ReadLines("$work\windows.txt")) {
            if ($l -match 'RMS_level=(.+)$') { if ($matches[1] -eq '-inf') { -200.0 } else { [double]$matches[1] } } } }
        ,[double[]]@($db)
    }
    if ($e[0].Count -eq 0 -or $e[0].Count -ne $e[1].Count) { return 999, -1 }
    $worst = -999.0; $at = -1
    for ($i = 0; $i -lt $e[0].Count; $i++) {
        $x = 10 * [math]::Log10(([math]::Pow(10, $e[0][$i] / 10) + 1e-6) / ([math]::Pow(10, $e[1][$i] / 10) + 1e-6))
        if ($x -gt $worst) { $worst = $x; $at = 2 * $i }
    }
    return [math]::Round($worst, 1), $at
}
function FrameCount($mp3) { return [int](& $fp -hide_banner -loglevel error -count_frames -select_streams a:0 -show_entries stream=nb_read_frames -of csv=p=0 $mp3 2>$null) }

Write-Host ("Seam-repair stall test: {0} threads, input {1}" -f $threads, (Split-Path -Leaf $album))
$totalReencodes = 0
foreach ($m in @(@{n="CBR256"; a=@("-b","256")}, @{n="VBR0"; a=@("-V","0")})) {
    Write-Host "=== $($m.n) ===" -ForegroundColor Cyan
    $bench = (& $exe --bench=4 -t $threads @($m.a) $album 2>&1 | Out-String)
    if ($bench -match 'bench: seams re-encodes=(\d+) seam-wait=([\d.]+)s \(([\d.]+)% of wall\)') {
        $re = [int]$matches[1]; $wait = [double]$matches[2]; $pct = [double]$matches[3]
        $totalReencodes += $re
        Write-Host ("  {0} seam re-encodes" -f $re)
        Check ("$($m.n): seam repair held up dispatch {0:N2} s, {1:N1}% of wall (limit {2}%)" -f $wait, $pct, $maxWaitPct) ($pct -lt $maxWaitPct)
    } else {
        Check "$($m.n): --bench reports seam statistics" $false
    }

    $mt = "$work\$($m.n)_mt.mp3"; $mt2 = "$work\$($m.n)_mt2.mp3"; $st = "$work\$($m.n)_st.mp3"
    $err = (& $exe --quiet -t $threads @($m.a) $album $mt 2>&1 | Out-String)
    Check "$($m.n): no single-threaded fallback" ($err -notmatch 'repacker produced an invalid frame')
    & $exe --quiet -t $threads @($m.a) $album $mt2 2>$null
    Check "$($m.n): two MT runs give identical bytes" ((Get-FileHash $mt).Hash -eq (Get-FileHash $mt2).Hash)
    Check "$($m.n): MT output decodes with zero errors" ((DecodeErrors $mt) -eq 0)
    & $exe --quiet -t 1 @($m.a) $album $st 2>$null
    $fm = FrameCount $mt; $fs = FrameCount $st
    Check "$($m.n): MT frame count equals single-threaded ($fm vs $fs)" (($fm -gt 0) -and ($fm -eq $fs))
    $ill = IllegalBlockSwitches $mt
    Check "$($m.n): MT output switches blocks legally (illegal granules: $ill)" ($ill -eq 0)
    # Repaired blocks must carry the right audio, not just the right number of
    # frames. MT and single-threaded encodes differ wherever a block starts with
    # a different bit reservoir: at CBR 256 they are -41 dB apart on this album
    # with the CBR bit budget, as with r6531, and -51 dB with stock 4.1's
    # padding. So each is measured against the source: aligned, MT is within
    # 0.1 dB of single-threaded; one block shifted by a frame adds 1.8-5.7 dB.
    $errMt = DiffRMS $mt $album; $errSt = DiffRMS $st $album
    Check "$($m.n): MT error against the source within 0.5 dB of single-threaded ($errMt vs $errSt dB)" (($errMt -ne "?") -and ($errSt -ne "?") -and ([double]$errMt -le [double]$errSt + 0.5))
    # That average hides a single bad frame, so look at every window as well.
    $w, $at = WorstWindowExcess $mt $st $album
    Check "$($m.n): no window of MT audio is more than $maxExcess dB further from the source than single-threaded (worst $w dB, frame $at)" ($w -le $maxExcess)
}
# A seam re-encode restarts the bit reservoir a few frames before the splice,
# and when the spliced frame still does not fit, closer to it. The encoder must
# still hear the audio before the splice. Without it, LAME chose block types
# there that cannot follow the granule already written (NORMAL straight into
# SHORT), which libmpg123 and FFmpeg decode differently; and with no frame of
# warm-up left it encoded the end of its dummy signal into the splice. On the
# x86-64 engine at 6 threads, this album's CBR 256 encode has such a seam.
Write-Host "=== CBR256, x86-64 engine, 6 threads ===" -ForegroundColor Cyan
$x = "$work\CBR256_sse2_t6.mp3"
$env:SUPERLAME_ENGINE = "sse2"
& $exe --quiet -t 6 -b 256 $album $x 2>$null; $okX = $LASTEXITCODE -eq 0
$xs = "$work\CBR256_sse2_st.mp3"
& $exe --quiet -t 1 -b 256 $album $xs 2>$null
Remove-Item Env:\SUPERLAME_ENGINE
$ill = IllegalBlockSwitches $x
Check "repaired seams switch blocks legally (illegal granules: $ill, first at frame $script:firstIllegal)" ($okX -and $ill -eq 0)
$w, $at = WorstWindowExcess $x $xs $album
Check "repaired seams are no more than $maxExcess dB further from the source than single-threaded (worst $w dB, frame $at)" ($w -le $maxExcess)

# The last block ends with LAME's end-of-file flush, which leaves fewer samples in
# the encoder's buffer than the flush between blocks. Re-encoding from that state
# played the last block 928 samples early and dropped a frame. These excerpts end
# mid-song and repair their last block, the second one down to 2 frames of
# warm-up. A repair tries 0-3 dummy frames at full warm-up (4 frames), then each
# shorter warm-up once: 8 re-encodes at most.
Write-Host "=== Last block repaired, x86-64 engine, 4 threads ===" -ForegroundColor Cyan
$env:SUPERLAME_ENGINE = "sse2"
foreach ($block in 99, 686) {
    $from = $block * 124 * 1152; $len = 288 * 1152 + 500
    $cut = "$work\last$block.wav"; $m = "$work\last${block}_mt.mp3"; $o = "$work\last${block}_st.mp3"
    & $ff -hide_banner -v error -y -ss ([string]($from / 44100 - 1)) -i $album -af "atrim=start_sample=44100:end_sample=$(44100 + $len)" -c:a pcm_s16le $cut
    $bench = (& $exe --bench -t 4 -V 0 $cut $m 2>&1 | Out-String)
    & $exe --quiet -t 1 -V 0 $cut $o 2>$null
    $re = if ($bench -match 're-encodes=(\d+)') { [int]$matches[1] } else { -1 }
    Check "block ${block}: the last block is repaired, in at most 8 re-encodes ($re)" ($re -gt 0 -and $re -le 8)
    & $ff -hide_banner -v error -y -i $m -f s16le "$work\last.pcm"
    $got = (Get-Item "$work\last.pcm").Length / 4
    Check "block ${block}: the output plays for the input's $len samples ($got)" ($got -eq $len)
    $w, $at = WorstWindowExcess $m $o $cut
    Check "block ${block}: the last block is no more than $maxExcess dB further from the source than single-threaded (worst $w dB, frame $at)" ($w -le $maxExcess)
    $ill = IllegalBlockSwitches $m
    Check "block ${block}: the last block switches blocks legally (illegal granules: $ill)" ($ill -eq 0)
}
Remove-Item Env:\SUPERLAME_ENGINE

# Guard against a vacuous pass: the input must actually exercise seam repair.
Check "seam repair was exercised (re-encodes: $totalReencodes)" ($totalReencodes -gt 0)

Write-Host ""
Write-Host ("RESULT: {0} passed, {1} failed" -f $pass, $fail) -ForegroundColor $(if ($fail -eq 0) { "Green" } else { "Red" })
exit $(if ($fail -eq 0) { 0 } else { 1 })
