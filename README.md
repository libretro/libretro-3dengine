# Libretro 3DEngine

A small libretro core for viewing 3D models, walking around in 3D scenes and looking at images on a field of cubes. It is meant for developers: a reference for writing hardware-rendered libretro cores, and a way to check a frontend's hardware rendering.

It is written in C89 and builds with no dependencies beyond the compiler and the platform's own graphics SDK or library. Everything else it needs, the Vulkan headers and the parts of libretro-common it uses, is in the tree.

## What it opens

| Content | What you get |
| --- | --- |
| `.obj` | **Model viewer**: turn and scale a Wavefront model |
| `.mtl` | **Scene walker**: walk and jump around in the `.obj` of the same name next to it, with collision detection |
| `.png`, `.jpg` | **Image viewer**: the image as a backdrop and on a grid of cubes you fly through |

To try it, load `assets/example-model/box.obj`, `assets/example-model/box.mtl` or `assets/blockDiamond.png`.

A model's textures can be PNG, JPEG, TGA or DDS files. Faces can have any number of corners and need not be convex; those without normals get flat ones. Materials can have a plain color, a texture or both, and be translucent, by `d` or `Tr` or by the alpha channel of the texture. Texture options, separate opacity maps (`map_d`) and bump maps are not used.

## Graphics APIs

| | Shaders |
| --- | --- |
| OpenGL, OpenGL ES 2 | GLSL, compiled when the core starts |
| Vulkan | SPIR-V, precompiled |
| Direct3D 9 | HLSL, compiled when the core starts |
| Direct3D 11 | DXBC, precompiled |
| Direct3D 12 | DXIL, precompiled |
| Metal (macOS, iOS, tvOS) | AIR, precompiled |
| deko3d (Nintendo Switch) | DKSH, precompiled |

All content works with all of them. The image viewer's cubes are drawn as instances of one cube. The grid is split into blocks: those out of view are skipped, and the nearest are drawn first. An OpenGL driver without instancing (before OpenGL 3.3 or OpenGL ES 3, and without the extensions for it) draws the same from a buffer with every cube in it, which for the largest grid is 2.4 GB instead of 25 MB.

The core uses the API the frontend prefers, which in RetroArch is the current video driver, and otherwise the first one the frontend accepts. Only the image viewer's camera option needs OpenGL, and asks for it.

## Controls

**Model viewer**

| Input | Action |
| --- | --- |
| D-pad, left stick | Turn the model |
| A, B, right stick up/down | Scale the model |

**Scene walker**

| Input | Action |
| --- | --- |
| Left stick | Walk and strafe |
| Right stick | Look around |
| D-pad up/down | Walk; with X held, look up and down |
| D-pad left/right | Turn |
| L, R | Strafe |
| B | Jump |
| Y (hold) | Move and turn faster, with the buttons |

**Image viewer**

| Input | Action |
| --- | --- |
| Mouse, right stick | Look around |
| D-pad | Fly and strafe |

**Lighting, in all of them**

| Input | Action |
| --- | --- |
| L2, R2, R3 | Raise the red, green or blue of the ambient light |
| Start (hold) | Change the X, Y or Z of the light itself instead |
| Select (hold) | Lower instead of raise |

## Core options

| Option | Applies to |
| --- | --- |
| Internal resolution | All |
| Cube size | Image viewer: the number of cubes along each edge of the grid, so 128 is over two million of them |
| Cube stride | Image viewer: the distance between cubes |
| Discard hack | Model viewer: cut out texels that are more than half transparent |
| VR | Scene walker: stereo with head tracking, on a frontend and headset that support it |
| Camera, camera framebuffer type | Image viewer: show the camera's picture instead of the image (OpenGL only) |
| Sensor | Image viewer: look around with the accelerometer |
| Location, its camera control and on-screen position | Scene walker and image viewer: move with the device's location |

Turning the camera, sensor or location on or off takes effect the next time content is loaded.

## Building

```
git clone https://github.com/libretro/libretro-3dengine
cd libretro-3dengine
make
```

This makes `3dengine_libretro.so`, `.dll` or `.dylib`, or for the Nintendo Switch the static library `3dengine_libretro_libnx.a`.

| Target | Command | Graphics APIs |
| --- | --- | --- |
| Linux | `make` | OpenGL, Vulkan |
| Linux, OpenGL ES 2 | `make platform=unix-gles` | OpenGL ES 2, Vulkan |
| Windows (MinGW) | `make` | OpenGL, Vulkan, Direct3D 9, 11 and 12 |
| macOS | `make` | OpenGL, Metal |
| iOS, tvOS | `make platform=ios-arm64` or `tvos-arm64` | OpenGL ES 2, Metal |
| Android | `ndk-build` | OpenGL ES 2, Vulkan |
| Nintendo Switch | `make platform=libnx` | OpenGL, deko3d |
| Nintendo Switch 2 | `make platform=libounce` | OpenGL ES 2, deko3d (drako3d) |

The Makefile also has targets for webOS, Emscripten and older versions of MSVC.

The Nintendo Switch build needs devkitPro's `switch-dev` and `switch-mesa` packages and makes a library that RetroArch is linked with. The Switch 2 build needs libounce and makes a module that RetroArch loads. deko3d is built in where the SDK has its header; the library itself is RetroArch's, and in a RetroArch without it the core uses OpenGL.

Options for `make`:

- `DEBUG=1` builds without optimization and with debug information.
- `C89_BUILD=1` builds as strict C89 and makes any deviation from it an error. Use it before sending a change.
- `HAVE_VULKAN`, `HAVE_D3D9`, `HAVE_D3D11`, `HAVE_D3D12`, `HAVE_METAL` and `HAVE_DEKO3D` turn a renderer on with `1` or off with `0`.

### Shaders

`engine/shaders` has one set of GLSL sources for Vulkan, Direct3D 11, Direct3D 12, Metal and deko3d, and what is compiled from it. After changing a source, run `tools/gen_shaders.sh`, `tools/gen_air.py` and `tools/gen_dksh.sh` and commit the result. The first needs `glslangValidator`, `spirv-cross`, `fxc` and `dxc`, the second `glslangValidator` and an old LLVM, the third deko3d's `uam`, and `uam2` for `tools/gen_dksh.sh drako3d`, the Switch 2's; a normal build needs none of them.

Metal gets AIR, the Apple Intermediate Representation, with no Metal source and none of Apple's tools in between: `tools/gen_air.py` translates the SPIR-V to it and writes the library Metal loads, for macOS 10.11, iOS 9, tvOS 9 and later. It explains where to get the LLVM. `tools/metal_test.c` draws the example files with it on a Mac and compares the frames with known ones; GitHub runs it on every push that changes the code. OpenGL and Direct3D 9 have shaders of their own, in `engine/gl_renderer.c` and `engine/shaders/mesh_hlsl.h`: change those along with the GLSL.

## Finding your way around

| Path | Contents |
| --- | --- |
| `libretro.c` | The libretro API, core options and the choice of graphics API |
| `program/modelviewer.c` | Model viewer and scene walker |
| `program/instancingviewer.c` | Image viewer |
| `engine/renderer.h` | The interface every renderer implements |
| `engine/*_renderer.c` | The renderers, one for each API |
| `engine/shaders/` | Shader sources and what is compiled from them |
| `engine/obj.c` | The `.obj` and `.mtl` parser |
| `engine/texture.c` | Image loading, through libretro-common |
| `helpers/` | Collision detection and location math |
| `libretro-common/` | Copied from RetroArch; make changes there first |

For an example of a hardware-rendered core with threaded video in mind, start with `engine/renderer.h` and one of the renderers. Vertices and decoded images are written straight into memory the GPU can read, and on Vulkan, Direct3D, Metal and deko3d the finished frame is handed to the frontend without a copy where its interface allows it.

## License

GNU General Public License, version 3 or later. See [license](license). The files in `libretro-common` and `include` have licenses of their own, stated in each.
