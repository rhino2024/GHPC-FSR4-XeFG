# FSR 4 + XeSS Frame Generation for Gunner, HEAT, PC!

AMD FSR 4.1 in GHPC. The game renders at a lower resolution and FSR rebuilds the full picture, so you get more frames
and better anti-aliasing than the game's own. Cards without FSR 4 get FSR 3.1.

Reticles, bloom, depth of field and the rest of the effects are drawn after FSR at full resolution, so the sights stay
sharp.

> [!NOTE]
> This is a standalone mod maintained by rhino2024, based on [marsattackk/GHPC-FSR4](https://github.com/marsattackk/GHPC-FSR4) (GPL-3.0).
> It adds **Intel XeSS frame generation (XeFG)**, and a `SuperResolution` switch (default **off**) that keeps the game at
> 1x — no FSR upscaling, only depth and motion for XeSS frame generation.
> It is a separate mod from the original **FSR 4 Upscaling** mod: don't install both at the same time (same hooks and
> swap-chain proxy), the mod manager lists them as conflicting.

> [!WARNING]
> **This is a janky mod.** GHPC is Direct3D 11 and FSR 4 only runs on Direct3D 12, so the mod runs FSR on a second
> device next to the game's and passes the frame back and forth every frame. It's a hack and it might give you
> glitches, crashes or worse performance. I've only tested it on my own PC (RX 9070 XT at 4K). If it doesn't work on
> yours, delete the DLL and you're back to the normal game.

## 中文说明

本模组是 rhino2024 维护的独立模组，基于 [marsattackk/GHPC-FSR4](https://github.com/marsattackk/GHPC-FSR4)（GPL-3.0）。在原有 FSR 超分与 AMD 帧生成之外，新增：

- **Intel XeSS 帧生成（XeFG）**：`XeSSFrameGeneration`（默认 `true`）——每两帧真实画面之间插入一帧生成帧，使用第二个 D3D12 交换链；AMD 和其它 DirectX 12 显卡都可以用，与 AMD 帧生成同时开启时优先使用 XeSS 帧生成。
- **`SuperResolution` 开关**（默认 `false`）：关闭时 FSR 不放大分辨率（保持 1x），只给 XeSS 帧生成提供深度与运动矢量；打开后才使用 `Quality` 里的 FSR 超分档位。
- **无边框全屏**：独占全屏下 XeSS 帧生成的代理交换链会阻塞或失败，因此开启 XeSS 帧生成且检测到独占全屏时，模组会在启动时把游戏切到无边框全屏，并在 MelonLoader 控制台记录一次日志。

本模组与原来的 FSR 4 Upscaling 模组不能同时安装（两者使用同一套钩子和交换链代理），模组管理器会把它们标记为冲突。安装：把 zip 里的 `Mods` 文件夹复制到有 `GHPC.exe` 的游戏目录（最终得到 `Mods\FSR4XeSS.dll`）；卸载就是删掉 `Mods\FSR4XeSS.dll` 和 `UserData\FSR4XeSS` 文件夹。设置项首次启动后位于 `UserData\MelonPreferences.cfg` 的 `[FSR 4]` 段。

**素材声明**：本模组不含任何 GHPC 游戏的模型、贴图、音频或其它美术素材，屏幕上的一切画面都来自游戏本体资源并由游戏在运行时加载；也没有进行重拓扑（retopo）处理。模组只包含代码以及 AMD / Intel 的运行时库。

## Installing it

1. Get [MelonLoader](https://github.com/LavaGang/MelonLoader/releases) 0.7.3 or newer into GHPC.
2. Download `GHPC-FSR4XeSS-<version>.zip` from [Releases](../../releases/latest).
3. Copy the `Mods` folder from the zip into the game folder, the one with `GHPC.exe` in it, so you end up with
   `Mods\FSR4XeSS.dll`.
4. Start the game. This mod starts with XeSS frame generation on and FSR upscaling off (`SuperResolution = false`);
   set `SuperResolution = true` for the FSR modes below, or `XeSSFrameGeneration = false` + `FrameGeneration = true`
   for AMD frame generation.

Needs Windows 10 or 11 and a Direct3D 12 card. FSR 4 itself needs a Radeon RX 9000 (RDNA 4), anything else gets
FSR 3.1. No other mods needed.

This is a standalone mod: don't install it alongside the original **FSR 4 Upscaling** mod (marsattackk/GHPC-FSR4); remove that one first.

To remove it, delete `Mods\FSR4XeSS.dll` and the `UserData\FSR4XeSS` folder.

## Modes

Press **F9** in game to step through them (Auto and Off are in the cycle too), or set one in the settings. The new mode
shows at the top of the screen for a couple of seconds.

| Mode | At 1080p renders at | At 4K renders at |
|---|---|---|
| NativeAA (FSR as anti-aliasing only) | 1920x1080 | 3840x2160 |
| Quality (default) | 1280x720 | 2560x1440 |
| Balanced | about 1130x635 | about 2260x1270 |
| Performance | 960x540 | 1920x1080 |
| UltraPerformance | 640x360 | 1280x720 |
| Auto | 1920x1080 to 960x540 | 3840x2160 to 1920x1080 |

The table above applies with `SuperResolution = true`. With the mod's default `SuperResolution = false` the game renders
at full resolution and the upscaling modes show `No upscaling (1x)`.

Auto moves the resolution to hold your target frame rate (90 by default), and only drops it when the graphics card is
actually what's holding you back.

The mod also switches off a few of the game's cameras that render every frame for nothing (first-person, map,
heat haze). Same picture, about 1 ms a frame back at 4K, and it works with FSR off too.

If FSR can't start, the mod says so in the MelonLoader console and the game carries on with its own anti-aliasing.

## Frame generation

Off by default (and ignored while `XeSSFrameGeneration` is on, which takes priority). Set `FrameGeneration = true` in
the settings and AMD's frame generation puts a generated frame between every two real ones, so 80 real frames come out
as about 160 on screen. It needs FSR on, any mode. On a Radeon RX 9000 it's FSR 4 frame generation, anything else gets
FSR 3.1's.

- It costs a bit: about 7 % of your real frames on my PC, so expect a touch more input lag than the frame counter suggests.
- It only steps in when the game runs below half your monitor's refresh rate, above that there's nothing to gain.
- I run it with the game's vsync off and its frame cap at 90. That's the setup I've tested.
- The HUD stays sharp, but trees right next to the camera can smear a bit when you swing the view fast. That's the
  generated frame guessing, not much I can do about it.

## XeSS frame generation (XeFG)

On by default (`XeSSFrameGeneration = true`). Intel's XeFG puts one generated frame between every two real ones through
its own D3D12 swap chain, and works on AMD and other DirectX 12 GPUs, not only Intel's. When both frame generation
settings are on, XeSS takes priority.

- It needs `Enabled = true`. `SuperResolution` can stay off (FSR stays at 1x and only supplies depth and motion) or be
  on for FSR upscaling as well.
- It only renders in borderless full screen: if the game is in exclusive full screen, the mod switches it to borderless
  full screen at startup and says so once in the MelonLoader console.
- If the XeSS bridge cannot start (for example another overlay already hooks the game's present), the reason is logged
  in the MelonLoader console and the game keeps running without it.
- XeSS is Intel's; this mod is not made or endorsed by Intel.

## Known limits

- The FSR 3.1 path has only been tested by forcing it on an FSR 4 card, and FSR 3.1 frame generation hasn't been run at
  all. If you're on something else, I'd like to hear how it goes.
- Trees are the most expensive thing in the sights and there's no free fix for them. Fewer pixels is what helps, which
  is what the modes are for.

## Bugs

Open an [issue](../../issues) with your graphics card, resolution and FSR mode, and attach `MelonLoader\Latest.log`
from the game folder.

<details>
<summary><b>Settings</b></summary>

After the first start, `UserData\MelonPreferences.cfg` has an `[FSR 4]` section (close the game before editing it):

| Setting | Values | Default |
|---|---|---|
| `Enabled` | true / false | true |
| `Quality` | NativeAA, Quality, Balanced, Performance, UltraPerformance, Auto | Quality |
| `Sharpness` | 0 to 1 | 0.2 |
| `Target frame rate` | Auto only, 0 is your display's refresh rate | 90 |
| `Auto minimum scale` | Auto only, 1.0 is full resolution | 1.0 |
| `Auto maximum scale` | Auto only, 2.0 is Performance | 2.0 |
| `Cycle key` | F1-F15, A-Z, 0-9 or None | F9 |
| `Show mode on screen` | true / false | true |
| `FrameGeneration` | true / false | false |
| `XeSSFrameGeneration` | true / false | true |
| `SuperResolution` | true / false | false |

The camera switches are in `[FSR4_Performance]`: `FpCameraIdle`, `FpCameraNoShadows`, `DistortionCameraForward` and
`MapCameraIdle` (on), `InstancerCameraFilter` (off, no measurable gain).

</details>

<details>
<summary><b>How it works (for devs)</b></summary>

Two halves: the C# mod hooks into Unity and GHPC, and a C++ bridge (`native\bridge.cpp`) runs FSR. The bridge, AMD's
three DLLs and Intel's two XeSS DLLs are embedded in `FSR4XeSS.dll` and unpacked to `UserData\FSR4XeSS` at start.

**Where FSR sits in the frame.** GHPC uses Unity's Post Processing Stack v2. While FSR is on, I force the main camera's
`PostProcessLayer` to TAA and a Harmony transpiler on `PostProcessLayer.Render` swaps its two TAA calls (the jittered
projection and `TemporalAntialiasing.Render`) for FSR's jitter and FSR's upscale. That way FSR gets the HDR colour
before exposure, the real depth (`ResolvedDepth`) and the motion vectors, and everything after the TAA slot (the game's
reticles and scope mask, depth of field, bloom, exposure, grain, grading) runs on FSR's full-size output. The player's
own anti-aliasing setting is put back when FSR goes off.

**Rendering below display size.** The main camera gets a display-size render target of mine, and its `camera.rect` is
shrunk to the render size only for the length of its render (`OnPreCull` to `OnPostRender`), so Unity and PPv2 size
everything before the TAA slot to the render size. A presenter camera of mine then blits the final picture to the
screen, before the first-person camera and the UI. The main camera can't render straight to the screen, cos Unity
puts all of a frame's screen cameras in one buffer sized by the first of them, and a shrunk main camera makes that
buffer small, so everything comes out blurry.

**The D3D11 to D3D12 bridge.** Unity calls into the bridge on the render thread through `IssuePluginEvent`. The bridge
makes a D3D12 device on the same adapter as the game's D3D11 one (by LUID), and the two share the colour, depth,
motion and output textures and two fences, one per direction. Each frame D3D11 copies the inputs and signals, the
D3D12 queue waits on that, runs FSR and signals back, and D3D11 waits on that before reading the output. Three
command allocator slots so neither side waits on the other longer than it has to. The bridge asks AMD's loader which
upscaler versions the driver offers and takes FSR 4 when it's there, FSR 3.1 when it isn't.

**XeSS frame generation.** With `XeSSFrameGeneration` on, the bridge hosts Intel's XeLL loader and XeFG swap chain
(`native\xess\bin\libxell.dll`, `libxess_fg.dll`) on a second D3D12 swap chain. A DXGI proxy wraps the game's own
present path: Present and Present1 are hooked with clean trampolines copied from the original entry points, so overlay
hooks (Steam and others) keep working and don't recurse, and XeFG presents a generated frame between two real ones.
The D3D11→D3D12 bridge still carries the colour, depth and motion inputs; `SuperResolution` only controls whether FSR
upscales them.

**The rest.**
- Mip bias: log2(render / display) - 1 on the game's textures while FSR is on, UI, fonts and reticles left alone,
  everything put back on off.
- History resets come from the game's own view-change events (switching sights or cameras).
- Auto runs one FSR context with the dynamic resolution flag, so a change of scale doesn't reset the history.
- Guards: the transpiler checks the patched IL, and if a game update moves the code it hooks, or nothing gets upscaled,
  FSR switches off for the session. If the bridge hits an error, FSR stops and the game falls back to its own
  anti-aliasing.
- Frame generation: the bridge hooks the game's `Present` through its swap chain and runs AMD's frame generation by hand
  on its D3D12 device, then presents the generated frame and the real one through the game's own chain, paced to half
  the real interval. AMD's own frame generation swap chain is out, cos DXGI won't take a second flip chain on Unity's
  window. It gets the frame before the overlay UI as its hudless input, which is what keeps the compass tape from doubling.

</details>

<details>
<summary><b>Building from source</b></summary>

C# (.NET Framework 4.7.2) plus a C++ half in `native\`. You need the .NET SDK 6+, GHPC with MelonLoader, CMake and the
Visual Studio 2022 C++ build tools, and AMD's `amd_fidelityfx_loader_dx12.dll`, `amd_fidelityfx_upscaler_dx12.dll` and
`amd_fidelityfx_framegeneration_dx12.dll` from the [FidelityFX SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) (`Kits\FidelityFX\signedbin`) in
`native\amd\` (or `-p:FsrSdkBin=<folder>`).

Intel's XeSS headers are already in `native\xess\inc\` and its two DLLs (`libxess_fg.dll`, `libxell.dll`) are in
`native\xess\bin\`; both are embedded into the built `FSR4XeSS.dll`.

```
dotnet build -c Release -p:GameDir="<GHPC folder>\Bin"
```

The DLL ends up in `bin\Release\FSR4XeSS.dll` with the native bridge, AMD's DLLs and Intel's XeSS DLLs embedded.

</details>

## Assets

The mod contains no models, textures, sounds or other GHPC game assets: only code and the AMD/Intel runtime DLLs.
Every image on screen is GHPC's own art, loaded by the game at runtime, and no retopology is involved.

## License

[GPL-3.0](LICENSE). AMD's FidelityFX headers in `native\ffx\` and the FSR DLLs are AMD's, under the MIT licence that
comes with the FidelityFX SDK. FSR is AMD's, and this mod isn't made or endorsed by AMD. Intel's XeSS headers and DLLs
(`native\xess\`) are Intel's, under the license they came with. XeSS is Intel's, and this mod isn't made or endorsed by
Intel.
