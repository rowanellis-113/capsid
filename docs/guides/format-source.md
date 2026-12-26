# Source Formatting

Run `python3 tools/format.py --check` from the repository root after
[installing the pinned tools](#setup).

## Tools and Style

| Source | Tool | Policy |
| --- | --- | --- |
| C/C++ | clang-format 23.1.5 | LLVM-derived, 4 spaces, 100 columns, left-aligned pointers; no include sorting, string splitting or comment reflow |
| JavaScript | Prettier 3.8.3 | 2 spaces, 100 columns, single quotes, preserved property quoting, LF; no embedded-language formatting |
| Selected development JSON | Prettier 3.8.3 | 2 spaces; parsed values must remain equal |
| Python | Ruff 0.17.5 | Python 3.12, 4 spaces, 100 columns, double quotes, LF; no import-sorting or lint autofix |

Acorn 8.15.0 independently compares JavaScript ASTs before writing, including
BigInt values and tagged-template raw strings. Prettier's CLI debug checker
cannot serialize some BigInt AST values, so the wrapper uses this explicit
comparison instead of skipping semantic checks. Regex flag order is canonical;
changes to flags, patterns, operators or values still fail.

`.editorconfig` supplies editor defaults and `.gitattributes` fixes maintained-code LF
checkout behavior on Windows. JSON normalization is limited to selected development
files; generated source locks retain their exact bytes. Blanket JSON/YAML EOL rules
can make a freshly checked-out repository dirty and correctly block Release builds. Formatter versions are exact: Python tools in
`tools/format-requirements.txt`, JavaScript tools and integrity in
`package.json` / `package-lock.json`.

## Setup

Use Node 24 and Python 3.12+. Dependencies are development-only, not linked into
the runtime. Do not install the Python tools globally.

Linux/macOS:

```sh
python3 -m venv .venv-format
.venv-format/bin/python -m pip install --only-binary=:all: -r tools/format-requirements.txt
npm ci --ignore-scripts
npm run format:check
```

Windows PowerShell:

```powershell
python -m venv .venv-format
if ($LASTEXITCODE -ne 0) { throw 'venv creation failed' }
& ./.venv-format/Scripts/python.exe -m pip install --only-binary=:all: -r tools/format-requirements.txt
if ($LASTEXITCODE -ne 0) { throw 'formatter installation failed' }
npm.cmd ci --ignore-scripts
if ($LASTEXITCODE -ne 0) { throw 'npm install failed' }
npm.cmd run format:check
if ($LASTEXITCODE -ne 0) { throw 'format check failed' }
```

The runner finds `.venv-format/bin` or `.venv-format/Scripts` without activation.
It rejects missing/wrong formatter versions. `WORKERLET_FORMAT_PYTHON` can select
an explicit Python interpreter; `--tool-dir` selects an alternate installed
Python-tool directory without changing PATH or global configuration.

## Commands

```sh
npm run format                 # apply all maintained-source formatting
npm run format:check           # read-only, nonzero for any mismatch
npm run format:list            # exact selected files, no tools needed
python3 tools/format.py --check --language cpp
python3 tools/format.py --write src/host/config.cc tests/test_host_admin_http.cc
```

On Windows use `npm.cmd` and `python`. Paths are repository-relative. The
runner batches argv safely on Windows and never traverses dependency/build
trees. An empty selection, unsupported/protected explicit file or version
mismatch is an error, not a silent successful check.

## Preserved Inputs

`tools/format-policy.json` is the shared selection allowlist. The default
covers maintained C/C++, JS and Python under src, include, js, tests, tools,
bench and examples, plus selected development package/config JSON.

Never apply a blanket formatter to:

- vendor, patches, licenses and installed dependencies;
- `tests/fixtures` and pinned `tests/wpt` inputs;
- the explicit first-party source inputs in `preservedInputs` (source-hash-bound
  primary capture models/clients/drivers and the mutation runner template);
- generated `js/streams.js`, `js/encoding-data`, `src/encoding_data` tables and `tools/encoding-data` locks;
- benchmark result directories, performance data/transports or captured reports;
- historical evidence/snapshots or machine-generated documentation status.

These are exact-byte inputs or are maintained through their own generators.
Their omission is deliberate, not permission to normalize them manually.
`preservedInputs` records exact SHA256 identities and the captures/consumers that
bind them; CI verifies these bytes as well as refusing their selection. If a live
capture input is intentionally replaced, its `archive` entry points to a ZIP
containing the original bytes at the original path. The old hash still binds
the archived source, while new reports fingerprint the live successor. JS AST
equivalence alone cannot preserve raw source hashes or textual mutation templates.
Markdown, CMake, shell and existing workflows keep their established styles;
this command does not claim to provide formatters for every file language.

## CI and Evidence

The **Formatting** workflow checks tool versions, file selection and
JavaScript syntax tree equivalence. The [test suite](run-tests.md) and
[native package checks](../reference/release-status.md) run separately.
