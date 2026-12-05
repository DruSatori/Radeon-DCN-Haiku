# Vendored upstream

| Item | Value |
|---|---|
| Tree | Linux, `torvalds/linux.git` |
| Commit | `65e4fd942f72a9dba0e4e257290c4fa1aa756854` (post 7.4-rc3, 2026-11-19), the measured tree |
| Vendored | `upstream/linux/` (637 files, unmodified, `upstream/MANIFEST.txt` sha256 per file) |
| Not vendored | `upstream/EXCLUDED.txt` (licence) |
| Fetched at configure time | 37 generated register headers, `tools/MANIFEST.regs.sha256` |
| Local changes | none in `upstream/`; the single-ASIC transform (`tools/single_asic.py`, diff in `patches/single_asic.diff`) is applied to build-directory copies |

Move the pin to a released tag before the first release (P1 plan 11.5):
update `COMMIT` in `tools/fetch_regs.py` and this file, then run

```
tools/extract_upstream.py --linux TREE --regen      # TREE: LF checkout (git archive), at the new commit
tools/single_asic.py --src upstream/linux --diff patches/single_asic.diff
tools/check_build.sh ...                            # expected-undefs, licence, stack, parity
```

A Windows checkout with `core.autocrlf=true` has CRLF files whose hashes do
not match the git blobs; extract from `git -c core.autocrlf=false archive`.
