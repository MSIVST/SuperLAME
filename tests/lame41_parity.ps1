# LAME 4.1 parity test.
# SuperLAME's encoder is LAME 4.1 as upstream ships it: same quality settings
# (bug #516 Variant A, no -q clamp), same output. Its one patch, the CBR bit
# budget, is on by default; --no-cbr-keep-bit-budget restores 4.1's outer
# loop, and with it a single-threaded SuperLAME encode must write the same MP3
# frames as stock LAME 4.1's own lame.exe built from the same source with the
# same flags
# (build/build_lame_reference.sh builds it like SuperLAME's x86-64 engine).
# Only the audio frames are compared: tags differ by design (SuperLAME writes
# its own ID3 tags and runs no ReplayGain analysis, which fills LAME tag fields).
# ffmpeg's mp3 demuxer drops the Info frame and tags, so the MD5 of the copied
# packets covers exactly the audio frames.
$ErrorActionPreference = "Continue"
# Repo root holding the built exe + test corpora. Override with SUPERLAME_ROOT.
$Root = if ($env:SUPERLAME_ROOT) { $env:SUPERLAME_ROOT } else { Split-Path -Parent $PSScriptRoot }
$exe  = "$Root\build\final\superlame-mt.exe"
$ref  = "$Root\build\lame41-ref\lame.exe"
$ff   = "$Root\ffmpeg.exe"
$fp   = "$Root\ffprobe.exe"
$work = "$Root\build\lame41parity"
New-Item -ItemType Directory -Force -Path $work | Out-Null
if (-not (Test-Path -LiteralPath $ref)) { Write-Error "Stock LAME 4.1 not built: run build/build_lame_reference.sh"; exit 1 }

$pass = 0; $fail = 0
function Check($name, $cond) {
    if ($cond) { Write-Host ("  PASS  " + $name) -ForegroundColor Green; $script:pass++ }
    else       { Write-Host ("  FAIL  " + $name) -ForegroundColor Red;   $script:fail++ }
}
function PacketMD5($mp3) { return (& $ff -hide_banner -loglevel error -i $mp3 -map 0:a -c copy -f md5 - 2>$null) }
function Packets($mp3) { return [int](& $fp -hide_banner -loglevel error -count_packets -select_streams a:0 -show_entries stream=nb_read_packets -of csv=p=0 $mp3 2>$null) }

# Signals that make the encoder work: transients (short blocks, reservoir
# swings), broadband noise, dense tonal content, a mono source, and a 22.05 kHz
# source (MPEG-2, 576-sample frames).
$corpus = @(
    @{ n = "complex";    ch = 2; src = "aevalsrc=0.4*sin(220*2*PI*t)+0.3*sin(440*2*PI*t)+0.2*sin(1760*2*PI*t)*sin(3*2*PI*t)+0.1*(random(0)*2-1):d=10:s=44100:c=stereo" },
    @{ n = "pink";       ch = 2; src = "anoisesrc=d=10:c=pink:r=44100:a=0.5" },
    @{ n = "transients"; ch = 2; src = "aevalsrc=0.8*(random(0)*2-1)*exp(-30*mod(t\,0.25))|0.8*(random(1)*2-1)*exp(-20*mod(t+0.1\,0.33)):d=10:s=44100" },
    @{ n = "mono";       ch = 1; src = "aevalsrc=0.5*sin(2*PI*(200+400*t)*t)+0.05*(random(0)*2-1):d=10:s=44100" },
    @{ n = "low22k";     ch = 2; src = "aevalsrc=0.4*sin(330*2*PI*t)+0.2*(random(0)*2-1)*exp(-10*mod(t\,0.5)):d=10:s=22050:c=stereo" }
)
foreach ($c in $corpus) {
    $c.wav = "$work\$($c.n).wav"
    & $ff -hide_banner -loglevel error -f lavfi -i $c.src -ac $c.ch -c:a pcm_s16le $c.wav -y 2>$null
}

# CBR at the default and at explicit qualities (-q 0..3 must not collapse onto
# -q 4, as the earlier Variant B clamp did), ABR, and VBR including fractional -V.
# Only settings that keep the input's sample rate: where LAME lowers the rate
# (-V 6.5 and up at 44.1 kHz), stock lame resamples inside the encoder while
# SuperLAME resamples beforehand with r8brain, so the audio differs by design.
$settings = @(
    @('-b','320'), @('-b','128'), @('-b','128','-q','0'), @('-b','192','-q','2'), @('-b','192','-q','7'),
    @('--abr','160'), @('-V','0'), @('-V','2'), @('-V','4.5'), @('-V','6')
)
$env:SUPERLAME_ENGINE = "sse2"   # the engine compiled like the reference lame.exe
Write-Host "=== SuperLAME -t 1 (x86-64 engine) vs stock LAME 4.1 ===" -ForegroundColor Cyan
foreach ($c in $corpus) {
    $set = if ($c.n -eq "low22k") { @(@('-b','64'), @('-V','2')) } else { $settings }
    foreach ($s in $set) {
        $tag = "$($c.n) $($s -join ' ')"
        $a = "$work\$($c.n)_$(($s -join '') -replace '[^\w.]','')_super.mp3"
        $b = $a -replace '_super\.mp3$', '_lame.mp3'
        & $exe --quiet -t 1 --no-cbr-keep-bit-budget @s $c.wav $a 2>$null; $okA = $LASTEXITCODE -eq 0
        & $ref --quiet @s $c.wav $b 2>$null;       $okB = $LASTEXITCODE -eq 0
        $same = $okA -and $okB -and (PacketMD5 $a) -eq (PacketMD5 $b)
        Check "$tag : same audio frames as stock LAME 4.1" $same
        if (-not $same) { Write-Host ("        exit super=$okA lame=$okB, frames super=$(Packets $a) lame=$(Packets $b)") }
    }
}
Remove-Item Env:\SUPERLAME_ENGINE

Write-Host ""
Write-Host "RESULT: $pass passed, $fail failed" -ForegroundColor $(if ($fail -eq 0) { "Green" } else { "Red" })
exit $(if ($fail -eq 0) { 0 } else { 1 })
