# Notices

MFG Unlocker's own code, in all past and future versions, is licensed under the Apache License 2.0 in
[LICENSE](LICENSE), with the attribution in [NOTICE](NOTICE). The sections below cover copies received under the earlier
licence and the parts that come from others.

## Copies and contributions under the MIT License

V1.2 to V1.8.2 were first published under the MIT License. Copies received under it keep it.

Contributions merged before the change were made under the MIT License. They remain the copyright of their authors:
Mateus Jorge, imagodata, thalixte, Andresodev and Giovanni-Eduard Lica.

> MIT License
>
> Copyright (c) 2026 Michael Robles
>
> Permission is hereby granted, free of charge, to any person obtaining a copy
> of this software and associated documentation files (the "Software"), to deal
> in the Software without restriction, including without limitation the rights
> to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
> copies of the Software, and to permit persons to whom the Software is
> furnished to do so, subject to the following conditions:
>
> The above copyright notice and this permission notice shall be included in all
> copies or substantial portions of the Software.
>
> THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
> IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
> FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
> AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
> LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
> OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
> SOFTWARE.

## Intel XeSS Frame Generation program data

MFGUnlocker.dll embeds compute shader programs (DXIL) that run the multi-frame model of Intel XeSS Frame Generation on
non-Intel GPUs. 46 of them are derived from programs in Intel's XeSS SDK (`libxess_fg.dll`) and were modified by this
project; the others are this project's own.

For XeMFG on Vulkan it also embeds SPIR-V translations of the programs XeSS Frame Generation creates there: 83
programs, 57 of them translated from programs in Intel's XeSS SDK, the others from this project's own programs.

The Intel-derived program data is Intel's work. It is not covered by this project's Apache License and remains subject to
Intel's licence terms for the XeSS SDK. MFG Unlocker does not include Intel's XeSS SDK binaries, model weights or tensors;
it uses the XeSS Frame Generation copy that comes with the game or OptiScaler.

Intel and XeSS are trademarks of Intel Corporation or its subsidiaries.

## NVIDIA Streamline interposer

The release includes NVIDIA's `sl.interposer.dll` from the Streamline SDK 2.14.1, unmodified and signed by NVIDIA, in
`Only for games without DLSS\RTXMFG-Streamline`. It is NVIDIA's work under the MIT License in
`source/native/third_party/streamline/LICENSE-Streamline.txt`; the third-party components the Streamline SDK names are
listed in `Streamline-3rd-party-licenses.md` beside it. Both files ship in that folder too. The Streamline plug-ins and
the DLSS and DLSS Frame Generation models are not included: MFG Unlocker uses the copies NVIDIA's driver downloads.

## FromSoftware frame rate limit

The places and the speed table that `source/native/fromsoft_fps_policy.h` uses to lift the 60 FPS limit in Elden Ring and
Sekiro come from uberhalit's EldenRingFpsUnlockAndMore (Copyright (c) 2022) and SekiroFpsUnlockAndMore (Copyright (c) 2019),
both under the MIT License:

> Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
> documentation files (the "Software"), to deal in the Software without restriction, including without limitation the
> rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit
> persons to whom the Software is furnished to do so, subject to the following conditions:
>
> The above copyright notice and this permission notice shall be included in all copies or substantial portions of the
> Software.
>
> THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
> WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
> COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
> OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

## Other components

MFGUnlocker.dll also carries the licences of Dear ImGui, MinHook and Ultimate ASI Loader, which retain their own terms.
