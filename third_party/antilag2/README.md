# AMD Anti-Lag 2 SDK header

From [GPUOpen-LibrariesAndSDKs/AntiLag2-SDK](https://github.com/GPUOpen-LibrariesAndSDKs/AntiLag2-SDK) at
`390aa4a8c8655d0ae6e90079db2c85e103a96da3`, unchanged: `ffx_antilag2_dx12.h` and `LICENSE.txt`. MIT License, Copyright (c)
Advanced Micro Devices, Inc.

The header is the whole SDK: it asks the Radeon driver's `amdxc64.dll`, already loaded with the D3D12 device, for its
Anti-Lag interface. `libs/video/rsx_al2.cpp` is the one file that includes it.
