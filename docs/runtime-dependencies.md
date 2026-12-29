# Runtime dependencies

The v0.6.0 binary package includes the community-modified `nvngx_dlssnr.dll`
`310.9.16.0` runtime (SHA-256 `A8A237A967469C455A84654932B513AB656FBAA1E0C44504B1E1BF0890F902B8`),
unchanged from v0.5.0 and matching the community compatibility build shipped
with Magpie Experimental 0.7.2.

[Project Laminar](https://github.com/SAOG0721/Laminar) **v0.5.0** (`MPL-2.0`,
combined under `GPL-3.0-only` per MPL-2.0 §3.3) and its 19 Shader Model 5.0
(`cs_5_0`) compute shaders are statically compiled directly into
`ResolveDlss5.ofx` — no extra optical-flow DLL is required at runtime.

Applicable NVIDIA terms, MPL-2.0 terms, and the separate community-modified
runtime status are recorded in [third-party notices](../THIRD_PARTY_NOTICES.md);
the binary bundle includes `Contents/licenses/Laminar-MPL-2.0.txt` and
`Contents/licenses/NVIDIA-RTX-SDK.txt` alongside AMD FidelityFX, NVIDIA Optical
Flow, and OFX Support Library notices. The plugin source is licensed under
GNU GPL v3 (`GPL-3.0-only`).

Installation uses the bundled `nvngx_dlssnr.dll` runtime by default. Dragging
another compatible, authorized `nvngx_dlssnr.dll` (such as the NVIDIA original
RTX 50 `310.9.16.0` build) onto `Install.cmd` or passing `-RuntimeDll <path>`
selects that file after validating PE x64 NGX exports and records its SHA-256 in
the restore receipt. Real NGX tests use the runtime selected for the build and
report its PE version in `Runtime Status`.

See [installation](RELEASE_INSTALL.md) and [README](../README.md). When NVIDIA
Optical Flow is selected, `nvofapi64.dll` is loaded dynamically from Windows
System32 at runtime.
