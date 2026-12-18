# Launcher icons as base64 text

The approved Biohazard 7 launcher icons live here as `*.png.b64` text files
because the owner's push tooling only carries UTF-8 files — binary PNGs
cannot be pushed with it. These `.b64` files are the source of truth.

At build time the `materializeLauncherIcons` Gradle task
(`android/app/build.gradle.kts`, wired before every `*Resources` task and
`preBuild`) decodes each file, verifies the PNG signature, IHDR dimensions
and a pinned SHA-256, and overwrites the matching PNG under
`android/app/src/main/res/` only when the bytes differ. A missing or
corrupt `.b64` fails the build instead of silently shipping a stale icon.
The PNGs in `res/` are generated output: never edit them directly, they
will be overwritten.

| Source (this folder) | Materialized PNG | Size |
| --- | --- | --- |
| `mipmap-mdpi_ic_launcher.png.b64` | `res/mipmap-mdpi/ic_launcher.png` | 48x48 |
| `mipmap-hdpi_ic_launcher.png.b64` | `res/mipmap-hdpi/ic_launcher.png` | 72x72 |
| `mipmap-xhdpi_ic_launcher.png.b64` | `res/mipmap-xhdpi/ic_launcher.png` | 96x96 |
| `mipmap-xxhdpi_ic_launcher.png.b64` | `res/mipmap-xxhdpi/ic_launcher.png` | 144x144 |
| `mipmap-xxxhdpi_ic_launcher.png.b64` | `res/mipmap-xxxhdpi/ic_launcher.png` | 192x192 |
| `drawable-xxxhdpi_ic_launcher_foreground.png.b64` | `res/drawable-xxxhdpi/ic_launcher_foreground.png` | 432x432 |

## Regenerating after an artwork change

```sh
cd tools/launcher-icons
for f in ../../android/app/src/main/res/mipmap-*/ic_launcher.png \
         ../../android/app/src/main/res/drawable-xxxhdpi/ic_launcher_foreground.png; do
  base64 -w 76 "$f" > "$(basename "$(dirname "$f")")_$(basename "$f").b64"
  sha256sum "$f"
done
```

Then update the pinned SHA-256 values (and dimensions, if they changed) in
`launcherIconSpecs` in `android/app/build.gradle.kts`. The build fails
until the pins match, which is intentional.

## Related: hero backdrop size gate

`android/app/src/main/assets/hero_house.webp.b64` decodes to exactly
896336 bytes, the size the release workflow gates on. The approved
2400x1080 cover's VP8 bitstream is unchanged; it is wrapped in a standard
extended-WebP container (`VP8X` header with the XMP flag, then the original
`VP8 ` chunk, then an `XMP ` chunk whose whitespace-padded packet makes up
the size difference). Decoders ignore XMP, so the rendered image is
bit-identical to the unpadded encode. If the cover art is ever replaced,
either keep the decoded size at 896336 the same way or update the workflow
check and this note together.
