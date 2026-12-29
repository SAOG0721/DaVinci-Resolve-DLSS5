# Third-party notices and binary boundary

Resolve DLSS5 Neural Filter is distributed under the **GNU General Public
License v3.0 (GPL-3.0-only)**; see [LICENSE](LICENSE).

The Feature 18 / DLSSNR integration, HDR Scheme B and Oklab/frequency detail
shaders, and the source build helper
`scripts/Generate-FidelityFXOpticalFlowShaders.ps1` derive from the
experimental fork of [Magpie](https://github.com/SAOG0721/Magpie) and share its
**GPL-3.0-only** license. Generated AMD FidelityFX shader programs remain AMD
FidelityFX SDK material under AMD's MIT terms.

The source repository does not vendor the following dependencies:

- Blackmagic Design DaVinci Resolve/OpenFX SDK.
- NVIDIA NGX/DLSS SDK headers and static loader library.
- NVIDIA display-driver components.
- Project Laminar v0.5.0 source/shaders, AMD FidelityFX SDK, and NVIDIA Optical Flow SDK headers.
- `nvngx_dlssnr.dll` or any other NVIDIA/community binary.

The plugin binary incorporates the OFX Support Library under its BSD-3-Clause
terms. Its required notice is included at
[`docs/licenses/OFX-Support-Library-BSD-3-Clause.txt`](docs/licenses/OFX-Support-Library-BSD-3-Clause.txt)
and is copied into every binary package under `ResolveDlss5.ofx.bundle/Contents/licenses/`.

Optical flow incorporates [Project Laminar](https://github.com/SAOG0721/Laminar)
**v0.5.0** under the
[Mozilla Public License 2.0 (MPL-2.0)](docs/licenses/Laminar-MPL-2.0.txt) (with
no "Incompatible With Secondary Licenses" notice), statically compiled into
`ResolveDlss5.ofx` with 19 embedded Shader Model 5.0 (`cs_5_0`) compute shaders
and combined into the Larger Work under **GPL-3.0-only** pursuant to MPL-2.0
Section 3.3. Its MPL-2.0 license text is copied into every binary package under
`ResolveDlss5.ofx.bundle/Contents/licenses/Laminar-MPL-2.0.txt`, and upstream
MPL-2.0 source code is available at <https://github.com/SAOG0721/Laminar>.

Optical flow also incorporates AMD FidelityFX SDK v2.3.0 optical-flow/backend
code and generated DXIL under [AMD MIT terms](docs/licenses/AMD-FidelityFX-MIT.txt),
and the NVIDIA Optical Flow CUDA API headers under
[NVIDIA Optical Flow MIT terms](docs/licenses/NVIDIA-OpticalFlow-MIT.txt). All
optical-flow notices are included in binary packages. Driver `nvofapi64.dll` is
loaded from Windows System32 and is never copied or redistributed by this
project.

The plugin binary also incorporates NVIDIA NGX/DLSS SDK loader material. That
material remains governed by the [NVIDIA RTX SDK License](docs/licenses/NVIDIA-RTX-SDK.txt),
not GPL-3.0. Every binary package includes the SDK license text and the required
notice: “This software contains source code provided by NVIDIA Corporation.”

The tagged GitHub Release may contain a separately supplied, community-modified
`nvngx_dlssnr.dll` as a runtime component. That DLL is not licensed under
GPL-3.0 and is not part of the Git source tree or GitHub's automatically
generated source archives. Users must independently ensure that their receipt
and use of that runtime are authorized.

For the v0.6.0 binary package:

- File version: `310.9.16.0` (community compatibility runtime, matching Magpie Experimental 0.7.2)
- SHA-256: `A8A237A967469C455A84654932B513AB656FBAA1E0C44504B1E1BF0890F902B8`
- The file is community-modified and must not be treated as an untouched or
  officially signed NVIDIA binary. Its Authenticode file hash may not match.
- Users may select another compatible, authorized DLSSNR runtime (such as the
  NVIDIA original RTX 50 `310.9.16.0` build) during installation by dragging it
  onto `Install.cmd` or passing `-RuntimeDll <path>`. Runtime provenance is
  recorded in [docs/runtime-dependencies.md](docs/runtime-dependencies.md).

DaVinci Resolve, OpenFX, NVIDIA, DLSS, RTX, NGX, and CUDA are trademarks or
registered trademarks of their respective owners. This project is unofficial
and is not endorsed by Blackmagic Design or NVIDIA.
