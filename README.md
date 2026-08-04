
# THAP

## Thin API Plugin Wrapper for VST3, CLAP and VST2

Format-agnostic, thin, VST3, CLAP and VST2 host wrappers built around a single
C++ interface (`PluginAPI.h`). Write one plugin implementation, get all
three formats without touching any wrapper code.

## Folder layout

```
THAP/
├── PluginAPI.h           interface every plugin implements against
├── Parameter.h           generic Parameter/Params model, shared by all formats
├── vst3/
│   ├── VST3Wrapper.cpp   generic VST3 (Travesty) wrapper
│   └── travesty/         vendored, license-clean VST3 SDK reimplementation
├── clap/
│   ├── CLAPWrapper.cpp   generic CLAP wrapper
│   └── clap/             vendored CLAP headers (upstream free-audio/clap-headers)
└── vst2/
    ├── VST2Wrapper.cpp   generic VST2 (VeStige) wrapper
    └── vestige.h         vendored, clean-room VST2-compatible header
```

None of the four `*Wrapper.cpp`/headers files in this folder reference
any concrete plugin - they only use `IPluginClient` and
`PluginDescriptor` from `PluginAPI.h`. Everything plugin-specific lives
in exactly one file that you write yourself, conventionally called
`PluginClient.cc`, sitting one level above this `THAP/` folder in
your own project.

## What you provide: `PluginClient.cc`

Three things, all declared in `PluginAPI.h`:

1. **`IPluginClient`** - implement this once for your engine. Key
   methods: `initEngine`, `selectVariant`, `getLatencySamples`,
   `process`, `params()`, `onParameterChanged`, `readState`/
   `saveState`, and the GUI hooks (`startGui`/`showGui`/`hideGui`/
   `quitGui`/`setParent`/`getGuiSize`/`resizeGui`/`setGuiScale`).
2. **`PluginDescriptor`** via `getPluginDescriptor()` - vendor/URL,
   per-format category strings, channel counts, and one
   `PluginVariantInfo` per instantiable plugin variant.
3. **`createPluginInstance(int variantIndex)`** - usually just
   `return new YourPluginClient();`.

`Parameter.h`'s `Params`/`Parameter` classes are the parameter model
all three wrappers expect from `IPluginClient::params()` - reuse them
as-is; don't reimplement your own.

## Project layout convention

```
your-plugin/
├── PluginClient.cc           <- the only file you write
├── THAP/                     <- this folder, verbatim, from any project already using it
├── vst3/YourPluginVST3.cpp   #include "../PluginClient.cc" + "../wrapper/vst3/VST3Wrapper.cpp"
├── clap/YourPluginClap.cpp   #include "../PluginClient.cc" + "../wrapper/clap/CLAPWrapper.cpp"
└── vst2/YourPluginVst.cpp    #include "../PluginClient.cc" + "../wrapper/vst2/VST2Wrapper.cpp"
```

Each format's entry point is a 2-line file - it just pulls in your
`PluginClient.cc` followed by the matching wrapper `.cpp`. This is a
single-translation-unit build per format: `PluginClient.cc` and the
wrapper end up compiled together, so no separate linking step or
shared library between them is needed.

## Format-specific headers in `PluginClient.cc`

`PluginDescriptor` carries fields for all three formats at once
(`vst3Category`, `clapFeature`, `vst2UniqueId`, ...), but the macros/
types needed to fill them in come from format-specific vendored
headers (`travesty/base.h`, `clap/plugin-features.h`, `vestige.h`).
Since `PluginClient.cc` is compiled into all three format builds, pick
one of:

- include all three headers unconditionally (cheapest in practice -
  they're small, vendored, and don't collide), or
- guard each include/field behind a per-format `-D` define set by
  each format's build target, e.g.:

```cpp
#if defined(VST3IPLUG)
#include "travesty/base.h"
#elif defined(CLAPIPLUG)
#include "clap/plugin-features.h"
#elif defined(VST2IPLUG)
#include "vestige.h"
#endif
```

with the matching fields inside `buildDescriptor()` guarded the same
way. Either approach works; the guarded version avoids pulling in
headers a given build doesn't need.

## `PluginDescriptor` reference

| Field | Used by | Notes |
|---|---|---|
| `vendor`, `url`, `email` | VST3, CLAP | |
| `vst3Category`, `vst3SubCategories`, `vst3SdkVersion` | VST3 | e.g. `"Audio Module Class"`, `"Fx\|EQ"` |
| `clapFeature` | CLAP | `const char* const*`, **NULL-terminated array**, e.g. `{ CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, CLAP_PLUGIN_FEATURE_EQ, NULL }` |
| `version` | VST3, CLAP | plain version string |
| `hasSidechainInput` | all | Opt in to receive a sidechain input bus (default `false`/`false`) |
| `numSidechainChannels`| all | fixed channel count of the sidechain input bus. |
| `numInputChannels`, `numOutputChannels` | all | fixed channel count of the single main audio bus per side; both wrappers derive their bus/port descriptions from these two numbers |
| `wantsMidiInput`, `wantsMidiOutput` | all | opt-in MIDI event ports (default `false`/`false` - costs nothing if unused). See "MIDI" below. |
| `variants` | all | at least one `PluginVariantInfo` |

`PluginVariantInfo` (one plugin variant/mode):

| Field | Used by | Notes |
|---|---|---|
| `id` | CLAP | e.g. `"com.vendor.PluginName.Variant"`, used verbatim as the CLAP plugin id |
| `name`, `description` | VST3, CLAP | |
| `vst3Uid[16]` | VST3 | raw 16 bytes, build via `V3_ID(...)` + `memcpy`; leave `{0}` if there's no VST3 build |
| `vst2UniqueId` | VST2 | classic FourCC, e.g. `CCONST('A','B','C','D')`; leave `0` if there's no VST2 build |
| `hiddenParams` | VST3, CLAP | parameter indices hidden from the host in this variant |

## MIDI

Opt-in via `PluginDescriptor::wantsMidiInput`/`wantsMidiOutput` (both
default `false` - no event bus/port is advertised at all, and neither
callback below is ever invoked, if you don't set them).

Raw MIDI only (status/data1/data2 - see `MidiEvent` in `PluginAPI.h`),
not structured note events. Timing is **block-resolution**: all events
for a block arrive in one call, in order, each carrying a
`sampleOffset`, but the wrappers do not currently split the audio
block at each event boundary.

Typical pattern: buffer note-on/off (and whatever else you care about)
in `processMidiIn()` as plain member state, consume that state in the
next `process()` call to drive synthesis.

**VST3 caveat**: only Note On/Off and Poly Pressure arrive as input
events. VST3's own spec routes CC/pitch bend/channel pressure *input*
through `IMidiMapping` + regular parameter automation instead of raw
events - `VST3Wrapper.cpp` does not implement `IMidiMapping`, so those
three message types never reach `processMidiIn()` on VST3 specifically
(they do on CLAP and VST2). Output is more complete: Note On/Off, Poly
Pressure, CC, pitch bend and channel pressure are all bridged via
`LegacyMIDICCOutEvent`; Program Change output has no VST3 equivalent
and is silently dropped.

## Per-format notes

**VST3 (`vst3/VST3Wrapper.cpp` + `vst3/travesty/`)**
- One binary can expose *all* variants (a real multi-class factory) -
  the host picks by `vst3Uid`. You could generate a uid with `gen_uid.sh`
  when in need.
- MIDI event bus (in/out) only exists if `wantsMidiInput`/
  `wantsMidiOutput` is set - see "MIDI" above for what's actually
  bridged.

**CLAP (`clap/CLAPWrapper.cpp` + `clap/clap/`)**
- Same as VST3: one binary, all variants, real factory, host picks by
  `id`.
- `audio_ports_count()` returns the number of *busses* (always `1`
  here, one per direction), not a channel count - channel count lives
  in `audio_ports_get()`'s `channel_count` field.
- MIDI: the `note-ports` extension is only registered at all if
  `wantsMidiInput`/`wantsMidiOutput` is set, declaring
  `CLAP_NOTE_DIALECT_MIDI` (raw MIDI, not CLAP's native note-event
  dialect) - this is the format where the raw-MIDI model fits most
  naturally, since that's what `CLAP_EVENT_MIDI` already is.

**VST2 (`vst2/VST2Wrapper.cpp` + `vst2/vestige.h`)**
- Classic VST2 has **no runtime factory** - a single binary exposes
  exactly *one* plugin. If `PluginDescriptor::variants` has more than
  one entry, pick which one this particular VST2 build exposes at
  compile time via `-DPLUGIN_VARIANT_INDEX=<n>` (default `0`); build
  one binary per variant.
- Parameter automation uses the host's normalized `0.0-1.0` range;
  the wrapper converts to/from the plugin's plain min/max range and
  reports GUI-driven changes back to the host via
  `audioMasterAutomate`.
- No host-to-plugin resize notification exists in VST2 (unlike VST3's
  `on_size` / CLAP's `set_size`) - only the reverse, a plugin-to-host
  *request* via `audioMasterSizeWindow`, which this wrapper does not
  send on its own.
- MIDI input arrives via `effProcessEvents`, called by the host just
  before `processReplacing()` for the same block - buffered
  internally and handed to `processMidiIn()` at the start of that call.
  Output goes back to the host via the `audioMasterProcessEvents`
  callback (plugin-to-host, not a queue the host reads later).
  `effCanDo("receiveVstMidiEvent"/"sendVstMidiEvent")` answers
  according to the two descriptor flags.
- `effGetParamName`'s buffer is only guaranteed 8 characters by the
  original VST2 spec; most modern hosts allocate more, but keep
  parameter names short if you need strict-spec compatibility.

## Licensing of the vendored headers

Each format's vendored SDK header carries its own license, independent
of the BSD-3-Clause license on `PluginAPI.h`/the wrappers or your own
`PluginClient.cc`. This is informational, not legal advice - check the
`LICENSE`/header text in each folder yourself before shipping.

| Folder | Upstream project | License | Notes |
|---|---|---|---|
| `vst3/travesty/` | [DISTRHO/DPF's Travesty](https://github.com/DISTRHO/DPF/tree/main/distrho/src/travesty) | **ISC** (permissive, GPL-compatible) | Clean-room VST3 C API, avoids the Steinberg VST3 SDK's own (GPLv3-or-commercial) license entirely. `LICENSE` file included in the folder. |
| `clap/clap/` | [free-audio/clap](https://github.com/free-audio/clap) | **MIT** (permissive) | Official upstream CLAP headers. |
| `vst2/vestige.h` | Javier Serrano Polo's VeStige header | **GPLv2-or-later** | Copyleft, unlike the other two. If you link this into your plugin, the resulting binary is a GPL derivative work - keep that in mind for closed-source VST2 builds. The header's own comment block also carries this explicit disclaimer: it was written without reference to Steinberg's VST2 SDK or agreement to its license. |

Practically: VST3 and CLAP builds here carry no copyleft obligation
from these headers; a VST2 build does, because of `vestige.h`.
`PluginAPI.h`, `Parameter.h` and the three `*Wrapper.cpp` files
themselves are BSD-3-Clause (see their own headers) - only the vendored
per-format SDK headers differ.

## Minimal examples

Here you find minimal working examples demoing how to use this wrapper:
[Synth Example](https://github.com/brummer10/THAP_Synth)
[Gain Example](https://github.com/brummer10/THAP_Gain)
