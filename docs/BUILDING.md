# Build SuperLAME 1.2.0 on Windows x64

## 1. Extract the source archive

Download `SuperLAME-1.2.0-source.zip` from the GitHub release. Extract it and
open PowerShell in the directory that contains the following four folders.

| Folder | Contents |
| --- | --- |
| `SuperLAME` | Frontend, dispatch code, dr_flac, Windows resources, build scripts, tests, and licenses |
| `lame-4.1` | Stock LAME 4.1 sources. The build patches a private copy for CBR. |
| `mpg123-1.34.1` | libmpg123 sources and CMake build files |
| `r8brain` | r8brain-free-src headers from revision `e71c31bf320f84210bb4bdcb57e296c39ce940f9` |

For a Git checkout, place the three dependency folders from the release archive
next to the checkout. The scripts use `build/lame-config.h` in the repository
for the encoder configuration.

## 2. Set up the tools

Install 64-bit LLVM, the Windows SDK and MSVC C++ build tools, CMake 3.27 or newer, MinGW Make,
and Git for Windows. Make `clang`, `clang++`, `llvm-ar`, `llvm-nm`, `llvm-objcopy`,
`llvm-rc`, `mingw32-make`, `cmake`, `patch`, and Git Bash available on PATH. Use the
Windows MSVC target shown by `clang --version`. The release was built with
LLVM 22.1.6.

## 3. Build the decoder

Run these commands from the directory containing the four source folders.
The prefix map removes the source directory from decoder diagnostic strings.
The decoder reads untrusted MP3 files, so it is built with stack cookies and
Control Flow Guard checks, like the frontend.

```powershell
$sourceDir = (Get-Location).Path.Replace('\','/')
$flags = "-O3 -DNDEBUG -D_DLL -D_MT -Xclang --dependent-lib=msvcrt -fstack-protector-strong -Xclang -cfguard -ffile-prefix-map=`"$sourceDir/=`""
cmake -S mpg123-1.34.1/ports/cmake -B build/mpg123-cmake -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_ASM_COMPILER=clang -DBUILD_SHARED_LIBS=OFF -DBUILD_LIBOUT123=OFF "-DCMAKE_C_FLAGS_RELEASE=$flags"
cmake --build build/mpg123-cmake --target libmpg123 --parallel
```

## 4. Build the encoder and executable

```powershell
$env:ROOT = '.'
$env:MT = 'SuperLAME/src'
$bash = "$env:ProgramFiles\Git\bin\bash.exe"
& $bash SuperLAME/build/build_dispatch.sh
& $bash SuperLAME/build/build_final.sh
.\build\final\SuperLAME-1.2.0.exe --version
```

The first script builds the SSE2, Zen 3, Zen 4, and Zen 5 encoder libraries.
The second links them with libmpg123 and the frontend. It also creates
`build/final/superlame-mt.exe` for the test scripts. Check that the resource
compiler reports success and that the executable's Windows file version is
`1.2.0`.

## 5. Run the tests

Place `ffmpeg.exe` and `ffprobe.exe` in the directory containing the four
source folders. To run the SQAM tests, place the 70 numbered EBU SQAM FLAC
files in a `SQAM` subdirectory.

```powershell
$env:SUPERLAME_ROOT = (Get-Location).Path
pwsh -NoProfile -File SuperLAME/tests/regression.ps1
& $bash SuperLAME/build/build_lame_reference.sh
pwsh -NoProfile -File SuperLAME/tests/lame41_parity.ps1
pwsh -NoProfile -File SuperLAME/tests/fuzz_input.ps1
pwsh -NoProfile -File SuperLAME/tests/sqam.ps1
```

The regression suite checks command-line parsing, output protection, encoded
frame counts, thread and engine comparisons, VBR mapping, tags, and decoding.
The SQAM suite runs five encoding modes on each track and checks eight
low-bitrate cases against single-thread frame counts.

The reference build uses unmodified LAME 4.1. The parity test selects the
baseline x86-64 engine, one thread, native rates and stock CBR allocation.
For the album test, set `SUPERLAME_STALL_INPUT` to the 44.1 kHz stereo WAV
of American Head Charge's *The Feeding* and run `tests/seam_stall.ps1`
from the project folder. The repair cases depend on the exact recording.
