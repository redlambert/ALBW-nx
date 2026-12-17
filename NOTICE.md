# Third-party notices

albw-nx.nro is built with these, each under its own license:

| Part | Used for | License |
| --- | --- | --- |
| [libnx](https://github.com/switchbrew/libnx) (switchbrew) | Switch system calls and services | ISC |
| [deko3d](https://github.com/devkitPro/deko3d) (fincs) | the renderer's GPU interface | zlib |
| [uam](https://github.com/devkitPro/uam) (devkitPro), commit 5a5afc2 | compiling missing shaders on the Switch | zlib; its parts imported from Mesa are MIT |
| devkitA64's newlib and libstdc++ | C and C++ runtime | their own licenses, shipped with devkitPro |
| [stb_image](https://github.com/nothings/stb) (Sean Barrett), commit 2186693 | reading texture pack PNGs (runtime/third_party/stb_image.h) | public domain or MIT |
| [stb_dxt](https://github.com/nothings/stb) (Fabian Giesen, Sean Barrett), commit 2186693 | compressing texture pack images to BC3 (runtime/third_party/stb_dxt.h) | public domain or MIT |
| [CityHash](https://github.com/google/cityhash) (Google) | texture pack hashes, as Citra computes them (runtime/gpu/dk/texpack.c, rewritten in C) | MIT |

Read as reference while writing our own code (no code copied):

| Project | What it helped with | License |
| --- | --- | --- |
| [fearkov/zakuro](https://github.com/fearkov/zakuro) | 3DS service and GPU behaviour | MIT |
| [gminustwo/msr2ds](https://github.com/gminustwo/msr2ds) | Samus Returns function discovery for MSR-nx, which this port grew from | GPL-2.0-or-later |
| [JohnUzoka/TriAevum-Switch](https://github.com/JohnUzoka/TriAevum-Switch) | 3DS to Switch porting lessons, deko3d shader approach | GPL-3.0-or-later |
| [3dbrew](https://www.3dbrew.org/) | 3DS hardware and service documentation | wiki |
| [Azahar](https://github.com/azahar-emu/azahar) (Citra's successor) | how Citra-format texture packs are named and hashed; checked against, not copied | GPL-2.0-or-later |

The game itself (code and data) is Nintendo's and is not included: every user supplies their own dump.
