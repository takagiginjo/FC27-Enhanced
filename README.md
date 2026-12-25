# FC27 Enhanced

## Introduction

Experimental PC Frostbite graphics add-on for EA SPORTS FC 27. The enhanced source and diagnostic probe are separate.

| Supported game | Graphics enhancements |
| --- | --- |
| [EA SPORTS FC 27](https://github.com/takagiginjo/FC27-Enhanced/tree/main) | Experimental pre-HUD vignette, CA/defocus, grading controls and native sharpening suppression. Temporal reconstruction and vector blur remain experimental; compatibility with other addons and game versions varies. |

Features vary by branch and build; successful compilation does not imply in-game validation. Experimental effects may need adjustment or fallback to native rendering.

## How to install

1. Back up your existing mod files and configuration. Close the game.
2. Download the package for your exact game and branch from [Releases](../../releases) or a successful [Actions build](../../actions). Extract the archive; do not install probe/debug artifacts.
3. Install [ReShade 6.8 with full add-on support](https://github.com/crosire/reshade/releases/tag/v6.8.0), where the selected package requires it. Only use add-ons where permitted (offline/single-player recommended).
4. Follow the game's package instructions for the exact directory. Remove previous versions of the same addon; preserve any required companion folders and DLLs. Only install the game-specific binary.
5. Launch and open the ReShade overlay (Home by default). Verify that the mod's panel appears before enabling effects.

An RTX GPU and a compatible separately obtained NVIDIA runtime are required for DLSS/DLAA, where offered; they are not requirements for standalone effects unless the selected build specifically says so.

Use the matching enhanced addon from a successful workflow, not the targeted probe. Add it to an existing working, permitted ReShade addon setup; remove conflicting versions. No anti-cheat bypass or game executable is included. Do not use add-ons in modes where prohibited.

## Menus and sliders

Use the Enhanced overlay to adjust native sharpening, lens and grading options available in your build. Leave experimental temporal settings off if unstable. Start with neutral lens settings and the lower sample preset where offered.

## Acknowledgements

Migrated from the user's original [AC-Probe-repo](https://github.com/takagiginjo/AC-Probe-repo) at commit 3a4910f. Thanks to ReShade and related rendering SDK contributors.

Thanks to [crosire and the ReShade contributors](https://github.com/crosire/reshade) and the maintainers of the underlying SDKs. Custom rendering and testing by the Enhanced project, with AI-assisted development. All upstream credits and license notices remain applicable. Unofficial community mods.

