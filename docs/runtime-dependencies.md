# Runtime dependencies

The v0.5.0 binary package includes the community-modified `nvngx_dlssnr.dll`
`310.9.16.0` runtime (SHA-256 `A8A237A967469C455A84654932B513AB656FBAA1E0C44504B1E1BF0890F902B8`),
the same community compatibility build shipped with Magpie Experimental 0.6.14.

Its applicable NVIDIA terms and separate community-modified status are recorded
in [third-party notices](../THIRD_PARTY_NOTICES.md); the binary bundle includes
`Contents/licenses/NVIDIA-RTX-SDK.txt` alongside AMD FidelityFX, NVIDIA Optical
Flow, and OFX Support Library notices. The plugin source is licensed under
GNU GPL v3 (`GPL-3.0-only`).

Installation uses the bundled runtime by default. Dragging another compatible,
authorized `nvngx_dlssnr.dll` (such as the NVIDIA original RTX 50 `310.9.16.0`
build) onto `Install.cmd` or passing `-RuntimeDll <path>` selects that file
after validating PE x64 NGX exports and records its SHA-256 in the restore
receipt. Real NGX tests use the runtime selected for the build and report its
PE version in `Runtime Status`.

See [installation](RELEASE_INSTALL.md) and [README](../README.md). NVIDIA
Optical Flow loads `nvofapi64.dll` from Windows System32 at runtime.
