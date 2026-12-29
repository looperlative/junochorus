# Juno Chorus — LV2 plugin

A Juno-60 style bucket-brigade chorus. Stereo in, stereo out.

One delay line, read by left and right **in counter-phase**. That is where the
width comes from — the two outputs are never the same signal, so **summing them
to mono partially cancels the effect**. Feed both outputs somewhere, or the pedal
will sound thinner than it is.

Two builds come out of this directory:

| | |
|---|---|
| `make` | native x86 bundle in `juno_chorus.lv2/`, for testing on the desktop |
| `./build-mod.sh` | aarch64 bundle, packaged as `juno_chorus-lv2-aarch64.tar.gz` for the LoopPad MOD device |

## Why this exists

The image already ships swh's `multivoiceChorus`, and it does not sound like a
chorus. Measured on the device, at the settings a pedalboard actually uses it
sweeps the delay by **0.35 ms**, for an envelope swing of 3.8 dB. Its modulation
is random rather than a periodic LFO, it is unipolar, it has no wet/dry control,
and it is mono. More voices makes it *smoother*, not stronger — that is its
stated design goal, and it is not the goal anyone reaching for a chorus has.

Same measurement, same rig, this plugin at its defaults: **27.8 dB**, for about
0.8 % of one core.

## Where the algorithm comes from

Ported from [peterall/junologue-chorus](https://github.com/peterall/junologue-chorus)
(MIT), a Juno-60 emulation for the Korg logue SDK, at commit `88bd175`
(28 Oct 2020). Nothing is compiled from it: its DSP primitives (`DelayLine`,
`SimpleLFO`, `BiQuad`) come from the SDK and it is written against
`usermodfx.h` for a Cortex-M4. Those are reimplemented in `juno_chorus.cpp`;
the constants are what was worth having.

A reference clone is kept untracked in `upstream/` for diffing. To get it:

```sh
git clone https://github.com/peterall/junologue-chorus upstream
git -C upstream checkout 88bd17537afbe305e1b7d6476732ff09a9eae46d
```

They are trustworthy because two independent efforts agree. Andy Harman
measured the hardware
([pendragon-andyh/Juno60](https://github.com/pendragon-andyh/Juno60/tree/master/Chorus));
upstream arrived at its numbers building the emulation:

| | upstream | Harman's measurement |
|---|---|---|
| LFO, chorus I | 0.513 Hz triangle | 0.513 Hz triangle |
| LFO, chorus II | 0.863 Hz triangle | 0.863 Hz triangle |
| Delay, left tap | 1.54 – 5.15 ms | 1.66 – 5.35 ms |
| Delay, right tap | 1.51 – 5.40 ms | 1.66 – 5.35 ms |

Harman also documents the two details that matter most: the right delay line's
modulation is **inverted, 180° against the left**, and there is a 12 dB low-pass
before the signal reaches the BBD chips.

### Deliberate departures

- **I+II is parallel, not vibrato.** On the hardware, both buttons in is a single
  9.75 Hz sweep over a narrow 3.3–3.7 ms range — a vibrato, not a chorus. This
  follows upstream in running both LFOs at −3 dB instead, which is what the
  TAL U-NO-LX does and what people expect the setting to sound like.
- **The delay input is averaged, not summed.** Upstream does `a + b`, which suits
  the Korg, whose input pair is a real stereo signal. Here a mono guitar is
  normally patched to both inputs, and summing would hand the delay twice the
  level and push `SoftLimit()` into audible compression. `0.5 * (l + r)` is unity
  for a correlated pair and for a single-side feed alike.
- **Rate and Depth are exposed.** The Juno has neither. Both default to the
  hardware behaviour, so the plugin is a strict superset.
- **Cubic interpolation** on the fractional delay read, where upstream is linear.
  Linear interpolation in a swept delay adds level ripple at the sweep rate.

## Building for the MOD device

```sh
./build-mod.sh                      # build, verify, write the tarball
./build-mod.sh --deploy root@HOST   # ...and install it on a running device
```

The tarball unpacks into `/data/mod/lv2`:

```sh
scp juno_chorus-lv2-aarch64.tar.gz root@HOST:/tmp/
ssh root@HOST 'mkdir -p /data/mod/lv2 && gzip -dc /tmp/juno_chorus-lv2-aarch64.tar.gz | tar xf - -C /data/mod/lv2'
ssh root@HOST '/etc/init.d/S65modhost restart && /etc/init.d/S66modui restart'
```

**Restart `mod-host` before `mod-ui`.** `S66modui` refuses to start while
mod-host is down, and each builds its lilv world once at process start, so
neither picks up a new bundle without a restart.

### Why `/data/mod/lv2` and not the image

It is the only writable directory in `LV2_PATH` — both `S65modhost` and
`S66modui` export `LV2_PATH="/usr/lib/lv2:/data/mod/lv2"`. A pedal put there can
be replaced without reflashing and survives an A/B upgrade.

### The toolchain

`build-mod.sh` links through the LoopPad rootfs compiler
(`Buildroot/build/output/host/bin/aarch64-buildroot-linux-gnu-g++`), not a
generic `aarch64-linux-gnu-g++`, so the `.so` is ABI-identical to the image by
construction. Set `LOOPPAD_ROOT` if the tree is not at `~/Sources/LoopPad_Unified`.
It needs the rootfs to have been built at least once.

The finished `.so` needs only `libc`, `libm`, `libgcc_s` and `libstdc++`, all of
which are in the image.

## Controls

| Port | Range | Default | |
|---|---|---|---|
| Mode | I / I+II / II | I | Which LFO is heard, as on the Juno's two buttons. I is 0.513 Hz, II is 0.863 Hz, I+II runs both at −3 dB. |
| Tone | 0 – 100 % | 50 % | Brightness of the BBD emulation. Sweeps the pre-delay low-pass over 2–23.5 kHz and the post-delay one over 6–23.5 kHz. Low is the dark, dull BBD voice. |
| Mix | 0 – 100 % | 50 % | Dry/wet, equal power. At 0 both sides are dry and there is no stereo width. |
| Rate | 0.25 – 4× | 1× | Multiplier on both LFO rates. Logarithmic, so 1× sits at noon. |
| Depth | 0 – 200 % | 100 % | Sweep width about the centre of the delay range. At 0 the delay is static and the chorus becomes a fixed comb. |

## Testing

```sh
make test      # offline DSP checks against the native build
make verify    # load the native bundle with lilv and check it
```

`make test` dlopens the native `.so` and drives the real LV2 entry points, so it
exercises the shipped code path rather than a copy of the maths. `make verify`
(and the same check inside `build-mod.sh`) loads the bundle through **lilv** —
the same library mod-host and mod-ui each build a world from at process start.
That is the check that matters: a bundle lilv cannot read does not appear in the
plugin browser at all, with no error and no log line.

Two of the DSP checks are worth knowing about, because both caught a real bug
while this was being written:

- **The centroid check.** With Depth at 0 the sweep freezes at the centre of the
  tap range, so a fully-wet impulse must come back at a delay that is known
  analytically. Every stage in the wet path preserves first moments — Catmull-Rom
  reproduces linear functions, and each one-pole contributes exactly 1/(2k) — so
  the expected centroid is arithmetic, not a fudge factor. It caught the read
  index being one sample short, `write()` having left the write head on the next
  free slot.
- **`mix 0` passes the dry signal through untouched.** This failed against an
  exponential gain smoother, which in float **stalls** short of its target: once
  the increment drops below half an ULP of the accumulator it rounds away, and
  the gain parks about 6e-5 from where it was asked to go. The gains ramp
  linearly across the block instead and land on the target exactly.

## The MOD pedal UI

`modgui.ttl` plus `modgui/` give mod-ui a real pedal instead of generic sliders —
without them mod-ui renders a plain slider list, which is the state most of the
bundles already on the device are in.

**The GUI is image-free** apart from the footswitch, which is mod-ui's own shared
asset at `/resources/pedals/footswitch.png`. The pedal body and the five knobs
are CSS gradients. That is deliberate: the obvious shortcut is to copy pedal art
out of one of the `dm-*` bundles, but those are GPL-3.0 and this plugin is MIT.

It works because mod-ui's control widget honours a `mod-widget-rotation`
attribute (`modgui.js`, `getAndSetSize`): with it set, mod-ui skips the filmstrip
sprite entirely and applies a CSS `transform: rotate()`, sweeping −135° to +135°.
**Without that attribute a knob with no `background-image` never initialises** —
mod-ui waits forever to measure a sprite that does not exist.

Five controls need two knob rows, so the pedal is 500px rather than the 431px of
its single-row sibling. The wrap is left to inline-block flow — three 66px knobs
are the most that fit across 230px, so Mode / Tone / Mix land on the first row
and Rate / Depth centre themselves under it.

Mode is an `lv2:enumeration`, and its knob's **value readout is the only place
the selected mode is named**. That is why `.mod-knob-value` must stay visible.

Two Mustache variables matter in the stylesheet:

- `{{{cns}}}` — a per-plugin class suffix, so two plugins' stylesheets cannot
  collide. It must appear on the pedal class in *both* the CSS and the icon HTML.
- `{{{ns}}}` — the query string that points `/resources/...` at *this* bundle.
  A bare `/resources/...` path with no `{{{ns}}}` falls through to mod-ui's
  shared assets, which is what the footswitch wants.

`modgui.ttl` reaches the host through a second `rdfs:seeAlso` in `manifest.ttl`,
kept as a separate statement so a host that cannot parse the MOD vocabulary still
finds the plugin.

### Regenerating the screenshot and thumbnail

```sh
make images     # or: python3 tools/make-modgui-images.py
```

Those two PNGs are only what mod-ui shows in the plugin browser, which cannot run
CSS. They are generated so their geometry can be kept in step with the
stylesheet. If they go missing mod-ui falls back to its own default pedal image,
so a stale one is cosmetic, never a broken plugin.

## The plugin URI

```
http://looperlative.com/plugins/juno_chorus
```

LV2 URIs are identifiers and are never fetched over the network, so the
`plugins/` path does not have to resolve to anything — it just leaves room for
siblings under the same namespace.

**Do not change it once a pedalboard references it.** A pedalboard stores the URI
of every plugin it contains, so changing it orphans them: the board loads with
the pedal silently missing rather than with an error.

It appears in five places, and all five must agree or the plugin will not load:
`manifest.ttl` (twice — the plugin and the modgui `seeAlso`), `juno_chorus.ttl`,
`modgui.ttl`, and `JUNO_URI` in `juno_chorus.cpp`. `tools/verify-bundle.py` and
`tools/test-dsp.c` both assert on it, so a half-finished rename fails the build
rather than shipping.

## License

MIT. See `LICENSE` — the algorithm's copyright is Peter Allwin's and
`SoftLimit()` is Émilie Gillet's; both must be reproduced in any distribution.
