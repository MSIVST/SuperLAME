# Publish a SuperLAME release

1. Update the version in `src/main.cpp`, `src/res/superlame.rc`, and
   `build/build_final.sh`. Update the README, the build instructions, and
   `docs/CHANGELOG.md`.
2. Build from the release sources and run the tests in `docs/BUILDING.md`.
   Check the CLI version, Windows file version, application icon, and target
   architecture.
3. Review the source diff, commit metadata, documentation, and archive
   manifests for private contact details, machine names, local paths, and
   credentials. Check ASCII and UTF-16 strings in the executable. Keep
   third-party license texts and copyright notices.
4. Commit the reviewed files. Tag that commit with `vX.Y.Z`. Record the commit
   ID in `SOURCE.txt` and in the release notes.
5. Package the executable, `README.md`, `CHANGELOG.md`, `SOURCE.txt`,
   `SHA256SUMS.txt`, `LICENSE`, `THIRD-PARTY.md`, and `licenses/` in
   `SuperLAME-X.Y.Z-win64.zip`. Package the tagged project and the source
   inputs used for its libraries in `SuperLAME-X.Y.Z-source.zip`.
6. Compare the executable in the ZIP with the tested file. Record SHA-256
   digests for the executable and both archives.
7. Push the release commit and tag. Publish the two archives with the change
   summary, test results, source commit, and checksums. Download both assets
   from the published release and verify their digests.

SuperLAME is distributed under GPL version 2 or later. Component licenses
and notices are listed in [THIRD-PARTY.md](THIRD-PARTY.md).
