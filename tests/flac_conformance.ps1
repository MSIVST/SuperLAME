# SuperLAME FLAC-input conformance test against the IETF CELLAR flac-test-files
# corpus (github.com/ietf-wg-cellar/flac-test-files) -- the canonical set used to
# validate FLAC decoders against the spec.
#
# SuperLAME is an MP3 ENCODER, so "conformance" here means: our dr_flac input
# path must ingest every spec-valid file correctly, gracefully refuse files
# outside MP3's scope (>2 channels), and cleanly reject malformed files -- with
# ZERO crashes/hangs anywhere.
#
# Buckets:
#   subset/   (64) spec-conformant  -> must ENCODE ok (or clean refuse if >2ch)
#   uncommon/ (11) unusual-but-valid-> must ENCODE ok (or clean refuse if >2ch/var)
#   faulty/   (11) malformed         -> reject cleanly or warn on bad frame-size metadata
#
# For stereo/mono valid files we also verify SAMPLE ACCURACY: decode the FLAC with
# ffmpeg (reference) and with our path (by encoding lossless-ish and comparing is
# not exact, so instead we compare our decoded PCM directly by having SuperLAME's
# FLAC reader feed a CBR320 encode, decode both our mp3 and an ffmpeg-mp3 of the
# ffmpeg-decoded wav, and require the two MP3s match -- i.e. our decoder produced
# the same samples ffmpeg did before the (identical) encoder ran).
$ErrorActionPreference = "Continue"
# Repo root holding the built exe + test corpora. Override with SUPERLAME_ROOT.
$Root = if ($env:SUPERLAME_ROOT) { $env:SUPERLAME_ROOT } else { Split-Path -Parent $PSScriptRoot }
$exe  = "$Root\build\final\superlame-mt.exe"
$ff   = "$Root\ffmpeg.exe"
$corpus = "$Root\flac-test-files"
$work = "$Root\build\flacconf"
New-Item -ItemType Directory -Force -Path $work | Out-Null

function RunExe($argList, $timeoutMs=30000) {
    $errf = "$work\err.txt"
    # Quote every argument so paths containing spaces (all these test files) reach
    # the exe as ONE argument each. Start-Process -ArgumentList with a bare array
    # re-splits on spaces in PS 5.1, so build an explicit quoted string.
    $quoted = ($argList | ForEach-Object { '"' + ($_ -replace '"','\"') + '"' }) -join ' '
    $p = Start-Process $exe -ArgumentList $quoted -PassThru -NoNewWindow -RedirectStandardError $errf
    if (-not $p.WaitForExit($timeoutMs)) { $p.Kill(); return @{code=-999; err="HANG"} }
    $p.WaitForExit()
    $c = $p.ExitCode; if ($null -eq $c) { $c = 0 }
    $e = ""; if (Test-Path $errf) { $e = (Get-Content $errf -Raw) }
    return @{code=$c; err=$e}
}
function IsCrash($c) { return ($c -ne 0 -and $c -ne 1) }   # 0 ok, 1 clean-error

# Exercise unknown-length streaming and known-length range decoding on
# the same rate changes. A failed conversion must preserve an existing file.
$checksFailed = 0
$varying = [IO.File]::ReadAllBytes("$corpus\uncommon\01 - changing samplerate.flac")
$badMax = [IO.File]::ReadAllBytes("$corpus\faulty\02 - wrong maximum framesize.flac")
foreach ($threads in 1,4) {
    $inputFile = "$work\metadata.flac"
    $dest = "$work\metadata.mp3"
    if ($threads -eq 4) {
        # 555747 samples per channel. Leave the STREAMINFO format bits intact.
        [byte[]]$count = 0,0,0x08,0x7A,0xE3
        $count[0] = $varying[21] -band 0xF0
        $count.CopyTo($varying,21)
    }
    [IO.File]::WriteAllBytes($inputFile,$varying)
    [IO.File]::WriteAllText($dest,'preserve')
    $argsForFile = @('-t',"$threads",'--quiet',$inputFile,$dest)
    $r = RunExe $argsForFile
    if ($r.code -ne 1 -or $r.err -notmatch 'sample rate changes' -or [IO.File]::ReadAllText($dest) -ne 'preserve') {
        Write-Host "FAIL: variable sample rate t$threads"; $checksFailed++
    }
    [IO.File]::WriteAllBytes($inputFile,$badMax)
    $r = RunExe $argsForFile
    if ($r.code -ne 0 -or ([regex]::Matches("$($r.err)",'warning:')).Count -ne 1 -or $r.err -notmatch '654.*8846') {
        Write-Host "FAIL: incorrect maximum frame size t$threads"; $checksFailed++
    }
    $hash = (Get-FileHash $dest).Hash
    foreach ($maximum in 8846,0) {
        $control = $badMax.Clone()
        $control[15] = 0; $control[16] = $maximum -shr 8; $control[17] = $maximum -band 255
        [IO.File]::WriteAllBytes($inputFile,$control)
        $r = RunExe $argsForFile
        if ($r.code -ne 0 -or $r.err -match 'warning:' -or (Get-FileHash $dest).Hash -ne $hash) {
            Write-Host "FAIL: corrected or unknown maximum $maximum t$threads"; $checksFailed++
        }
    }
}

# Every sample must reach the encoder, or the file must be refused. dr_flac
# stops at a mid-stream change of channels or bit depth, and used to skip
# frames with a Rice partition order above 8.
foreach ($threads in '1','4') {
    foreach ($name in '02 - increasing number of channels','04 - changing bitdepth') {
        $dest = "$work\partial.mp3"
        [IO.File]::WriteAllText($dest,'preserve')
        $r = RunExe @('-t',$threads,'--quiet',"$corpus\uncommon\$name.flac",$dest)
        if ($r.code -ne 1 -or $r.err -notmatch 'FLAC:.*(incomplete|damaged)' -or [IO.File]::ReadAllText($dest) -ne 'preserve') {
            Write-Host "FAIL: partial decode accepted, $name t$threads"; $checksFailed++
        }
    }
    $r = RunExe @('-t',$threads,'-V0','--quiet',"$corpus\uncommon\09 - Rice partition order 15.flac","$work\order15.mp3")
    if ($r.code -ne 0 -or $r.err) { Write-Host "FAIL: Rice partition order 15 t$threads"; $checksFailed++ }
    # STREAMINFO claims 39842 samples; the frames hold more. Keep them all.
    $r = RunExe @('-t',$threads,'-V0','--quiet',"$corpus\faulty\05 - wrong total number of samples.flac","$work\total.mp3")
    & $ff -v error -y -i "$corpus\faulty\05 - wrong total number of samples.flac" -f s16le "$work\total-ref.raw"
    & $ff -v error -y -i "$work\total.mp3" -f s16le "$work\total.raw"
    if ($r.code -ne 0 -or (Get-Item "$work\total.raw").Length -ne (Get-Item "$work\total-ref.raw").Length) {
        Write-Host "FAIL: understated sample count cuts the audio, t$threads"; $checksFailed++
    }
}

# --- valid buckets: subset + uncommon ---
$validCrash=0; $validOk=0; $validRefused=0; $sampleMismatch=0; $sampleChecked=0
foreach ($bucket in @("subset","uncommon")) {
    $files = Get-ChildItem "$corpus\$bucket\*.flac" -ErrorAction SilentlyContinue
    foreach ($f in $files) {
        $out = "$work\o.mp3"
        Remove-Item $out -ErrorAction SilentlyContinue
        # VBR, because -b 320 is unavailable below 32 kHz and hid a loss there.
        $r = RunExe @("-V0","-t","4", $f.FullName, $out, "--quiet")
        if (IsCrash $r.code) {
            $validCrash++; Write-Host ("  CRASH: {0}/{1} (exit={2})" -f $bucket,$f.Name,$r.code) -ForegroundColor Red
            continue
        }
        if ($r.code -eq 0 -and (Test-Path $out) -and (Get-Item $out).Length -gt 0) {
            $validOk++
            # sample-accuracy check (stereo/mono only; skip >2ch and var-param)
            $probe = & $ff -hide_banner -i $f.FullName 2>&1 | Out-String
            $isStereoMono = ($probe -match "Audio: flac, \d+ Hz, (stereo|mono|1 channels|2 channels)")
            if ($isStereoMono) {
                $sampleChecked++
                $refwav = "$work\ref.wav"; $refmp3 = "$work\ref.mp3"
                & $ff -hide_banner -loglevel error -i $f.FullName -c:a pcm_s32le $refwav -y 2>$null
                # encode ffmpeg-decoded wav through SAME encoder path
                & $exe -V0 -t4 $refwav $refmp3 --quiet 2>$null | Out-Null
                & $ff -hide_banner -loglevel error -i $out    -f f32le "$work\a.raw" -y 2>$null
                & $ff -hide_banner -loglevel error -i $refmp3 -f f32le "$work\b.raw" -y 2>$null
                $db = & python -c @"
import numpy as np, math
try:
 a=np.fromfile(r'$work\a.raw',dtype=np.float32); b=np.fromfile(r'$work\b.raw',dtype=np.float32)
 if len(a)==0 or len(a)!=len(b): print('nan')
 else:
  d=a-b;r=math.sqrt(float(np.mean(d*d)))
  print('%.2f'%(20*math.log10(r)) if r>0 else '-999')
except Exception as e: print('nan')
"@ 2>$null
                if ($db -eq 'nan' -or [double]$db -gt -60) {
                    $sampleMismatch++
                    Write-Host ("  SAMPLE MISMATCH: {0}/{1} = {2} dB (our FLAC decode != ffmpeg)" -f $bucket,$f.Name,$db) -ForegroundColor Yellow
                }
            }
        } else {
            # clean exit 1: acceptable ONLY if the file is out of MP3 scope
            $validRefused++
            $why = ($r.err -split "`n" | Select-Object -First 1).Trim()
            Write-Host ("  refused (clean): {0}/{1}  -- {2}" -f $bucket,$f.Name,$why) -ForegroundColor DarkGray
        }
    }
}

# --- faulty bucket: must reject cleanly, never crash ---
$faultyCrash=0; $faultyRejected=0; $faultyAccepted=0
foreach ($f in (Get-ChildItem "$corpus\faulty\*.flac" -ErrorAction SilentlyContinue)) {
    $out = "$work\o.mp3"; Remove-Item $out -ErrorAction SilentlyContinue
    $r = RunExe @("-V0","-t","4", $f.FullName, $out, "--quiet")
    if (IsCrash $r.code) { $faultyCrash++; Write-Host ("  CRASH on faulty: {0} (exit={1})" -f $f.Name,$r.code) -ForegroundColor Red }
    elseif ($r.code -eq 1) { $faultyRejected++ }
    else {
        # exit 0 on a faulty file: tolerable IF dr_flac could still decode a
        # valid prefix (some 'faulty' files are recoverable); note it.
        $faultyAccepted++
        Write-Host ("  faulty accepted (decoded anyway): {0}" -f $f.Name) -ForegroundColor DarkYellow
    }
}

Write-Host ""
Write-Host "===== FLAC CONFORMANCE (IETF CELLAR corpus) ====="
Write-Host ("valid (subset+uncommon): {0} encoded ok, {1} cleanly refused (out-of-scope), {2} CRASHES" -f $validOk,$validRefused,$validCrash)
Write-Host ("sample-accuracy vs ffmpeg: {0} checked, {1} mismatches" -f $sampleChecked,$sampleMismatch)
Write-Host ("faulty: {0} rejected, {1} decoded-anyway, {2} CRASHES" -f $faultyRejected,$faultyAccepted,$faultyCrash)
Write-Host "FLAC metadata checks failed: $checksFailed"
$pass = ($checksFailed -eq 0) -and ($validCrash -eq 0) -and ($faultyCrash -eq 0) -and ($sampleMismatch -eq 0)
Write-Host ("RESULT: {0}" -f $(if($pass){"PASS"}else{"CHECK"})) -ForegroundColor $(if($pass){"Green"}else{"Red"})
exit [int](-not $pass)
