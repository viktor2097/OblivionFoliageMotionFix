# Oblivion Remastered Foliage Motion Fix

Some foliage shaders miscalculate where vegetation was in the previous frame, producing incorrect motion vectors. This fix reduces shimmering and smearing without changing the wind animation.

Install [ReShade with full add-on support](https://reshade.me/). With the game closed, place `FoliageMotionFix.addon64` in `OblivionRemastered\Binaries\Win64` next to the game executable.

The fix starts enabled. Toggle **ReShade → Add-ons → Oblivion Foliage Motion Fix → Apply wind fix** to compare in game.

If Ultra+ or another tweak sets `r.Velocity.EnableVertexDeformation` to `0`, restore it to `2` (Auto) so the game uses the corrected motion data.

The shader correction was written with AI.

[MIT license](LICENSE). If you reuse the fix, credit to viktor2097 is appreciated.
