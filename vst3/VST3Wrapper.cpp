
/*
 * VST3Wrapper.cpp
 *
 * Generic VST3 (Travesty) wrapper.
 * Does not need to be changed for a new plugin,
 * all that's required is implementing PluginAPI.h.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (C) 2025 brummer <brummer@web.de>
 */


#include "PluginAPI.h"

#include "travesty/factory.h"
#include "travesty/view.h"
#include "travesty/component.h"
#include "travesty/audio_processor.h"
#include "travesty/edit_controller.h"
#include "travesty/events.h"

#include <algorithm>
#include <cstdlib>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <string>

#if defined(_WIN32)
# define PLUGIN_EXPORT __declspec(dllexport)
#else
# define PLUGIN_EXPORT __attribute__ ((visibility ("default")))
#endif


/****************************************************************
 ** helper
 */

static void asciiToUtf16(int16_t* dst, const char* src, int32_t dstSizeInChars) {
    int32_t i = 0;
    for (; src[i] != '\0' && i < dstSizeInChars - 1; ++i)
        dst[i] = static_cast<int16_t>(static_cast<unsigned char>(src[i]));
    dst[i] = 0;
}

static void utf16ToAscii(char* dst, const int16_t* src, int32_t dstSize) {
    int32_t i = 0;
    for (; src[i] != 0 && i < dstSize - 1; ++i)
        dst[i] = static_cast<char>(src[i]);
    dst[i] = '\0';
}

static double normalisedToPlain(const Parameter& p, double normalised) {
    return p.min + normalised * (p.max - p.min);
}

static double plainToNormalised(const Parameter& p, double plain) {
    const double range = p.max - p.min;
    return range != 0.0 ? (plain - p.min) / range : 0.0;
}

static bool isHiddenInVariant(const PluginVariantInfo& v, int idx) {
    for (int hid : v.hiddenParams)
        if (hid == idx) return true;
    return false;
}

static v3_speaker_arrangement channelsToArrangement(int channels) {
    switch (channels) {
        case 1: return V3_SPEAKER_M;
        case 2: return V3_SPEAKER_L | V3_SPEAKER_R;
        case 4: return V3_SPEAKER_L | V3_SPEAKER_R | V3_SPEAKER_LS | V3_SPEAKER_RS;   // quad
        default: return (channels > 0) ? ((v3_speaker_arrangement(1) << channels) - 1) : 0;
    }
}

// the layout in use: the one the host picked, else the default of the descriptor
static ChannelLayout currentLayout(const IPluginClient* plugin) {
    const PluginDescriptor& d = getPluginDescriptor();
    if (plugin->channelLayout.inputs || plugin->channelLayout.outputs) return plugin->channelLayout;
    return ChannelLayout{d.numInputChannels, d.numOutputChannels};
}

/****************************************************************
 ** MIDI: translate between v3_event and the wrapper's raw MidiEvent.
 */

static constexpr uint8_t kV3CtrlAfterTouch = 128;
static constexpr uint8_t kV3CtrlPitchBend  = 129;

static bool v3EventToMidi(const v3_event& ev, MidiEvent* out) {
    switch (ev.type) {
        case V3_EVENT_NOTE_ON: {
            const auto& n = ev.note_on;
            const uint8_t vel = (uint8_t)std::lround(std::max(0.0f, std::min(1.0f, n.velocity)) * 127.0f);
            out->data[0] = uint8_t(0x90 | (n.channel & 0x0F));
            out->data[1] = uint8_t(n.pitch & 0x7F);
            out->data[2] = vel;
            out->size = 3;
            return true;
        }
        case V3_EVENT_NOTE_OFF: {
            const auto& n = ev.note_off;
            const uint8_t vel = (uint8_t)std::lround(std::max(0.0f, std::min(1.0f, n.velocity)) * 127.0f);
            out->data[0] = uint8_t(0x80 | (n.channel & 0x0F));
            out->data[1] = uint8_t(n.pitch & 0x7F);
            out->data[2] = vel;
            out->size = 3;
            return true;
        }
        case V3_EVENT_POLY_PRESSURE: {
            const auto& p = ev.poly_pressure;
            const uint8_t pres = (uint8_t)std::lround(std::max(0.0f, std::min(1.0f, p.pressure)) * 127.0f);
            out->data[0] = uint8_t(0xA0 | (p.channel & 0x0F));
            out->data[1] = uint8_t(p.pitch & 0x7F);
            out->data[2] = pres;
            out->size = 3;
            return true;
        }
        default:
            return false;
    }
}


static bool midiToV3Event(const MidiEvent& m, v3_event* out) {
    if (m.size == 0) return false;
    const uint8_t status = m.data[0] & 0xF0;
    const uint8_t channel = m.data[0] & 0x0F;

    std::memset(out, 0, sizeof(*out));
    out->bus_index = 0;
    out->flags = V3_EVENT_IS_LIVE;

    switch (status) {
        case 0x90: // note on (velocity 0 == note off, per MIDI convention)
            if (m.data[2] == 0) {
                out->type = V3_EVENT_NOTE_OFF;
                out->note_off.channel = channel;
                out->note_off.pitch = m.data[1];
                out->note_off.velocity = 0.0f;
                out->note_off.note_id = -1;
            } else {
                out->type = V3_EVENT_NOTE_ON;
                out->note_on.channel = channel;
                out->note_on.pitch = m.data[1];
                out->note_on.velocity = m.data[2] / 127.0f;
                out->note_on.tuning = 0.0f;
                out->note_on.length = 0;
                out->note_on.note_id = -1;
            }
            return true;
        case 0x80:
            out->type = V3_EVENT_NOTE_OFF;
            out->note_off.channel = channel;
            out->note_off.pitch = m.data[1];
            out->note_off.velocity = m.data[2] / 127.0f;
            out->note_off.note_id = -1;
            return true;
        case 0xA0:
            out->type = V3_EVENT_POLY_PRESSURE;
            out->poly_pressure.channel = channel;
            out->poly_pressure.pitch = m.data[1];
            out->poly_pressure.pressure = m.data[2] / 127.0f;
            out->poly_pressure.note_id = -1;
            return true;
        case 0xB0:
            out->type = V3_EVENT_LEGACY_MIDI_CC_OUT;
            out->midi_cc_out.cc_number = m.data[1];
            out->midi_cc_out.channel = (int8_t)channel;
            out->midi_cc_out.value = (int8_t)m.data[2];
            out->midi_cc_out.value2 = 0;
            return true;
        case 0xD0: // channel pressure / aftertouch
            out->type = V3_EVENT_LEGACY_MIDI_CC_OUT;
            out->midi_cc_out.cc_number = kV3CtrlAfterTouch;
            out->midi_cc_out.channel = (int8_t)channel;
            out->midi_cc_out.value = (int8_t)m.data[1];
            out->midi_cc_out.value2 = 0;
            return true;
        case 0xE0: // pitch bend (14-bit: data[1]=LSB, data[2]=MSB)
            out->type = V3_EVENT_LEGACY_MIDI_CC_OUT;
            out->midi_cc_out.cc_number = kV3CtrlPitchBend;
            out->midi_cc_out.channel = (int8_t)channel;
            out->midi_cc_out.value = (int8_t)m.data[1];
            out->midi_cc_out.value2 = (int8_t)m.data[2];
            return true;
        default:
            return false;
    }
}

/****************************************************************
 ** v3_audio_processor
 */

struct wrap_processor : v3_audio_processor_cpp {
    std::atomic_int refcounter{1};
    IPluginClient* const plugin;
    const int variantIndex;

    wrap_processor(IPluginClient* p, int variant) : plugin(p), variantIndex(variant) {
        query_interface = query_interface_processor;
        ref             = ref_processor;
        unref           = unref_processor;

        proc.set_bus_arrangements    = set_bus_arrangements;
        proc.get_bus_arrangement     = get_bus_arrangement;
        proc.can_process_sample_size = can_process_sample_size;
        proc.get_latency_samples     = get_latency_samples;
        proc.setup_processing        = setup_processing;
        proc.set_processing          = set_processing;
        proc.process                 = process;
        proc.get_tail_samples        = get_tail_samples;
    }

    static v3_result V3_API query_interface_processor(void* self, const v3_tuid iid, void** iface) {
        wrap_processor* const p = *static_cast<wrap_processor**>(self);
        if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_audio_processor_iid)) {
            ++p->refcounter;
            *iface = self;
            return V3_OK;
        }
        *iface = nullptr;

        return V3_NO_INTERFACE;
    }

    static uint32_t V3_API ref_processor(void* self) {
        return ++(*static_cast<wrap_processor**>(self))->refcounter;
    }

    static uint32_t V3_API unref_processor(void* self) {
        return --(*static_cast<wrap_processor**>(self))->refcounter;
    }

    static v3_result V3_API set_bus_arrangements(void* self, v3_speaker_arrangement* inputs, int32_t numIn,
                                                        v3_speaker_arrangement* outputs, int32_t numOut) {
        const PluginDescriptor& d = getPluginDescriptor();
        const int32_t expectedIn = d.hasSidechainInput ? 2 : 1;
        if (numIn != expectedIn || numOut != 1) return V3_NOT_IMPLEMENTED;
        if (d.hasSidechainInput && inputs[1] != channelsToArrangement(d.numSidechainChannels))
            return V3_NOT_IMPLEMENTED;
        // the default layout, or one of the further ones
        std::vector<ChannelLayout> allowed = d.channelLayouts;
        allowed.push_back({d.numInputChannels, d.numOutputChannels});
        for (const ChannelLayout& l : allowed)
            if (inputs[0] == channelsToArrangement(l.inputs) && outputs[0] == channelsToArrangement(l.outputs)) {
                (*static_cast<wrap_processor**>(self))->plugin->channelLayout = l;
                return V3_OK;
            }

        return V3_NOT_IMPLEMENTED;
    }

    static v3_result V3_API get_bus_arrangement(void* self, int32_t direction, int32_t idx, v3_speaker_arrangement* arr) {
        const PluginDescriptor& d = getPluginDescriptor();
        const ChannelLayout layout = currentLayout((*static_cast<wrap_processor**>(self))->plugin);
        if (direction == V3_INPUT) {
            if (idx == 0) { *arr = channelsToArrangement(layout.inputs); return V3_OK; }
            if (idx == 1 && d.hasSidechainInput) { *arr = channelsToArrangement(d.numSidechainChannels); return V3_OK; }
            return V3_INVALID_ARG;
        }
        if (idx != 0) return V3_INVALID_ARG;
        *arr = channelsToArrangement(layout.outputs);

        return V3_OK;
    }

    static v3_result V3_API can_process_sample_size(void*, int32_t symbolicSampleSize) {

        return symbolicSampleSize == V3_SAMPLE_32 ? V3_OK : V3_NOT_IMPLEMENTED;
    }

    static uint32_t V3_API get_latency_samples(void* self) {
        wrap_processor* const p = *static_cast<wrap_processor**>(self);

        return p->plugin->getLatencySamples();
    }

    static v3_result V3_API setup_processing(void* self, v3_process_setup* setup) {
        wrap_processor* const p = *static_cast<wrap_processor**>(self);
        p->plugin->initEngine(static_cast<uint32_t>(setup->sample_rate), 25, 1);
        p->plugin->selectVariant(p->variantIndex);

        return V3_OK;
    }

    static v3_result V3_API set_processing(void*, v3_bool) { return V3_OK; }

    static v3_result V3_API process(void* self, v3_process_data* data) {
        wrap_processor* const p = *static_cast<wrap_processor**>(self);
        Params& params = p->plugin->params();
        if (data->input_params != nullptr) {
            v3_param_changes* const changes = v3_cpp_obj(data->input_params);
            const int32_t count = changes->get_param_count(data->input_params);
            for (int32_t i = 0; i < count; ++i) {
                v3_param_value_queue** const queue = changes->get_param_data(data->input_params, i);
                if (queue == nullptr) continue;
                v3_param_value_queue* const q = v3_cpp_obj(queue);
                const v3_param_id id = q->get_param_id(queue);
                if ((int)id >= params.getParamCount()) continue;

                const int32_t points = q->get_point_count(queue);
                if (points <= 0) continue;
                int32_t sampleOffset = 0;
                double normalised = 0.0;
                q->get_point(queue, points - 1, &sampleOffset, &normalised);
                const double plain = normalisedToPlain(params.getParameter(id), normalised);
                params.setParam(id, plain);
                p->plugin->onParameterChanged(id, plain);
            }
        }

        if (data->output_params != nullptr && params.controllerChanged.load(std::memory_order_acquire)) {
            v3_param_changes* const outChanges = v3_cpp_obj(data->output_params);
            for (int i = 0; i < params.getParamCount(); ++i) {
                if (!params.isParamDirty(i)) continue;
                v3_param_id id = static_cast<v3_param_id>(i);
                int32_t queueIdx = 0;
                v3_param_value_queue** const queue = outChanges->add_param_data(data->output_params, &id, &queueIdx);
                if (queue != nullptr) {
                    int32_t pointIdx = 0;
                    v3_cpp_obj(queue)->add_point(queue, 0, plainToNormalised(params.getParameter(i), params.getParam(i)), &pointIdx);
                }
                params.setParamDirty(i, false);
            }
            params.controllerChanged.store(false, std::memory_order_release);
        }

        // Host transport, the state bits are those of the VST3 ProcessContext
        TransportInfo transport;
        if (const v3_process_context* t = data->ctx) {
            transport.valid = true;
            transport.playing = (t->state & (1u << 1)) != 0;
            transport.hasPosition = (t->state & (1u << 9)) != 0;
            transport.hasTempo = (t->state & (1u << 10)) != 0;
            transport.hasTimeSig = (t->state & (1u << 13)) != 0;
            transport.tempo = t->bpm;
            transport.position = t->project_time_quarters;
            transport.numerator = t->time_sig_numerator;
            transport.denominator = t->time_sig_denom;
        }
        p->plugin->setTransport(transport);

        // MIDI input
        const PluginDescriptor& d = getPluginDescriptor();
        if (d.wantsMidiInput && data->input_events != nullptr) {
            v3_event_list* const events = v3_cpp_obj(data->input_events);
            const uint32_t count = events->get_event_count(data->input_events);
            if (count > 0) {
                static constexpr uint32_t kMaxMidiEvents = 256; // dropped silently beyond this per block
                MidiEvent midiBuf[kMaxMidiEvents];
                uint32_t midiCount = 0;
                for (uint32_t i = 0; i < count && midiCount < kMaxMidiEvents; ++i) {
                    v3_event ev;
                    if (events->get_event(data->input_events, (int32_t)i, &ev) != V3_OK) continue;
                    MidiEvent& m = midiBuf[midiCount];
                    m.sampleOffset = (uint32_t)std::max(0, ev.sample_offset);
                    if (v3EventToMidi(ev, &m)) ++midiCount;
                }
                if (midiCount > 0) p->plugin->processMidiIn(midiBuf, midiCount);
            }
        }

        if (data->nframes <= 0 || data->num_output_buses < 1)
            return V3_OK;

        const int32_t mainInCh = (data->num_input_buses >= 1) ? data->inputs[0].num_channels : 0;
        const int32_t outCh = data->outputs[0].num_channels;
        // The sidechain bus may not be present at all this block - the
        // host may only activates it once the user has actually routed
        // something into it
        const bool sidechainActive = d.hasSidechainInput && data->num_input_buses >= 2;
        const int32_t sideInCh = sidechainActive ? data->inputs[1].num_channels : 0;

        const ChannelLayout layout = currentLayout(p->plugin);
        if (mainInCh != layout.inputs || outCh != layout.outputs ||
            (sidechainActive && sideInCh != d.numSidechainChannels)) {
            const int32_t n = mainInCh < outCh ? mainInCh : outCh;
            for (int32_t ch = 0; ch < n; ++ch) {
                float* const src = data->inputs[0].channel_buffers_32[ch];
                float* const dst = data->outputs[0].channel_buffers_32[ch];
                if (src != dst) std::memcpy(dst, src, data->nframes * sizeof(float));
            }

            return V3_OK;
        }

        static constexpr int32_t kMaxChannels = 32;
        float* inPtrs[kMaxChannels];
        int32_t totalInCh = 0;
        for (int32_t ch = 0; ch < mainInCh && totalInCh < kMaxChannels; ++ch)
            inPtrs[totalInCh++] = data->inputs[0].channel_buffers_32[ch];
        if (sidechainActive)
            for (int32_t ch = 0; ch < sideInCh && totalInCh < kMaxChannels; ++ch)
                inPtrs[totalInCh++] = data->inputs[1].channel_buffers_32[ch];

        float* const* out = data->outputs[0].channel_buffers_32;
        for (int32_t ch = 0; ch < outCh && ch < mainInCh; ++ch)
            if (out[ch] != inPtrs[ch]) std::memcpy(out[ch], inPtrs[ch], data->nframes * sizeof(float));

        p->plugin->process(static_cast<uint32_t>(data->nframes), inPtrs, static_cast<uint32_t>(totalInCh),
                                                                   out, static_cast<uint32_t>(outCh));

        // MIDI output
        if (d.wantsMidiOutput && data->output_events != nullptr) {
            static constexpr uint32_t kMaxMidiEvents = 256;
            MidiEvent midiOut[kMaxMidiEvents];
            const uint32_t midiCount = p->plugin->processMidiOut(midiOut, kMaxMidiEvents);
            if (midiCount > 0) {
                v3_event_list* const outEvents = v3_cpp_obj(data->output_events);
                for (uint32_t i = 0; i < midiCount; ++i) {
                    v3_event ev;
                    if (!midiToV3Event(midiOut[i], &ev)) continue;
                    ev.sample_offset = (int32_t)std::min<uint32_t>(midiOut[i].sampleOffset, (uint32_t)data->nframes - 1);
                    outEvents->add_event(data->output_events, &ev);
                }
            }
        }

        return V3_OK;
    }

    static uint32_t V3_API get_tail_samples(void*) { return 0; }
};

/****************************************************************
 ** v3_plugin_view
 */

struct wrap_view : v3_plugin_view_cpp {
    std::atomic_int refcounter{1};
    IPluginClient* const plugin;
    bool guiCreated = false;

    explicit wrap_view(IPluginClient* p) : plugin(p) {
        query_interface = query_interface_view;
        ref             = ref_view;
        unref           = unref_view;

        view.is_platform_type_supported = is_platform_type_supported;
        view.attached                   = attached;
        view.removed                    = removed;
        view.on_wheel                   = on_wheel;
        view.on_key_down                = on_key_down;
        view.on_key_up                  = on_key_up;
        view.get_size                   = get_size;
        view.on_size                    = on_size;
        view.on_focus                   = on_focus;
        view.set_frame                  = set_frame;
        view.can_resize                 = can_resize;
        view.check_size_constraint      = check_size_constraint;
    }

    static v3_result V3_API query_interface_view(void* self, const v3_tuid iid, void** iface) {
        wrap_view* const v = *static_cast<wrap_view**>(self);
        if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_plugin_view_iid)) {
            ++v->refcounter;
            *iface = self;
            return V3_OK;
        }
        *iface = nullptr;

        return V3_NO_INTERFACE;
    }

    static uint32_t V3_API ref_view(void* self) {

        return ++(*static_cast<wrap_view**>(self))->refcounter;
    }

    static uint32_t V3_API unref_view(void* self) {

        return --(*static_cast<wrap_view**>(self))->refcounter;
    }

    static v3_result V3_API is_platform_type_supported(void*, const char* platformType) {

        return std::strcmp(platformType, V3_VIEW_PLATFORM_TYPE_NATIVE) == 0 ? V3_OK : V3_NOT_IMPLEMENTED;
    }

    static v3_result V3_API attached(void* self, void* parent, const char* platformType) {
        wrap_view* const v = *static_cast<wrap_view**>(self);
        if (std::strcmp(platformType, V3_VIEW_PLATFORM_TYPE_NATIVE) != 0)
            return V3_NOT_IMPLEMENTED;

        if (!v->guiCreated) {
            v->plugin->startGui(parent);
            v->guiCreated = true;
        }
        v->plugin->setParent(parent);
        v->plugin->showGui();

        return V3_OK;
    }

    static v3_result V3_API removed(void* self) {
        wrap_view* const v = *static_cast<wrap_view**>(self);
        if (v->guiCreated) {
            v->plugin->quitGui();
            v->guiCreated = false;
        }

        return V3_OK;
    }

    static v3_result V3_API on_wheel(void*, float) { return V3_NOT_IMPLEMENTED; }
    static v3_result V3_API on_key_down(void*, int16_t, int16_t, int16_t) { return V3_NOT_IMPLEMENTED; }
    static v3_result V3_API on_key_up(void*, int16_t, int16_t, int16_t) { return V3_NOT_IMPLEMENTED; }

    static v3_result V3_API get_size(void* self, v3_view_rect* rect) {
        wrap_view* const v = *static_cast<wrap_view**>(self);
        int w = 0, h = 0;
        v->plugin->getGuiSize(w, h);
        rect->left = 0; rect->top = 0; rect->right = w; rect->bottom = h;
        return V3_OK;
    }

    static v3_result V3_API on_size(void* self, v3_view_rect* rect) {
        wrap_view* const v = *static_cast<wrap_view**>(self);
        if (v->guiCreated)
            v->plugin->resizeGui(rect->right - rect->left, rect->bottom - rect->top);
        return V3_OK;
    }

    static v3_result V3_API on_focus(void*, v3_bool) { return V3_OK; }
    static v3_result V3_API set_frame(void*, v3_plugin_frame**) { return V3_OK; }
    static v3_result V3_API can_resize(void*) { return V3_TRUE; }
    static v3_result V3_API check_size_constraint(void*, v3_view_rect*) { return V3_OK; }

};

/****************************************************************
 ** v3_edit_controller
 */

/****************************************************************
 ** state streams: any size, any bytes (a state is not limited to text)
 */

static std::string read_state_stream(v3_bstream** stream, v3_bstream* s) {
    std::string state;
    char buf[4096];
    for (;;) {
        int32_t n = 0;
        if (s->read(stream, buf, static_cast<int32_t>(sizeof(buf)), &n) != V3_OK || n <= 0) break;
        state.append(buf, static_cast<size_t>(n));
    }
    return state;
}

static void write_state_stream(v3_bstream** stream, v3_bstream* s, const std::string& state) {
    const char* p = state.data();
    size_t left = state.size();
    while (left > 0) {
        const int32_t chunk = static_cast<int32_t>(left > 0x100000 ? 0x100000 : left);
        int32_t written = 0;
        if (s->write(stream, const_cast<char*>(p), chunk, &written) != V3_OK || written <= 0) break;
        p += written;
        left -= static_cast<size_t>(written);
    }
}

struct wrap_controller : v3_edit_controller_cpp {
    std::atomic_int refcounter{1};
    IPluginClient* const plugin;
    const int variantIndex;
    wrap_view* viewPtr = nullptr;

    // The host's handler, for the latency. The plugin calls from its own thread, the
    // callback holds the link, not the controller, so it stays valid after the
    // controller is gone.
    struct LatencyLink {
        std::mutex m;
        v3_component_handler** handler = nullptr;
    };
    std::shared_ptr<LatencyLink> latLink;

    explicit wrap_controller(IPluginClient* p, int variant) : plugin(p), variantIndex(variant) {
        query_interface = query_interface_controller;
        ref             = ref_controller;
        unref           = unref_controller;

        base.initialize = initialize;
        base.terminate  = terminate;

        ctrl.set_component_state           = set_component_state;
        ctrl.set_state                      = set_state;
        ctrl.get_state                      = get_state;
        ctrl.get_parameter_count            = get_parameter_count;
        ctrl.get_parameter_info             = get_parameter_info;
        ctrl.get_parameter_string_for_value = get_parameter_string_for_value;
        ctrl.get_parameter_value_for_string = get_parameter_value_for_string;
        ctrl.normalised_parameter_to_plain  = normalised_parameter_to_plain;
        ctrl.plain_parameter_to_normalised  = plain_parameter_to_normalised;
        ctrl.get_parameter_normalised       = get_parameter_normalised;
        ctrl.set_parameter_normalised       = set_parameter_normalised;
        ctrl.set_component_handler          = set_component_handler;
        ctrl.create_view                    = create_view;

        latLink = std::make_shared<LatencyLink>();
        std::shared_ptr<LatencyLink> l = latLink;
        plugin->setLatencyChangedCallback([l]() {
            std::lock_guard<std::mutex> g(l->m);
            if (l->handler)
                v3_cpp_obj(l->handler)->restart_component(l->handler, V3_RESTART_LATENCY_CHANGED);
        });
        // titles, ranges and the hidden flag of the parameters changed
        plugin->setParametersChangedCallback([l]() {
            std::lock_guard<std::mutex> g(l->m);
            if (l->handler)
                v3_cpp_obj(l->handler)->restart_component(l->handler,
                    V3_RESTART_PARAM_TITLES_CHANGED | V3_RESTART_PARAM_VALUES_CHANGED);
        });
    }

    ~wrap_controller() {
        set_handler(nullptr);
        delete viewPtr;
    }

    void set_handler(v3_component_handler** h) {
        if (h) v3_cpp_obj_ref(h);
        v3_component_handler** old;
        {
            std::lock_guard<std::mutex> g(latLink->m);
            old = latLink->handler;
            latLink->handler = h;
        }
        if (old) v3_cpp_obj_unref(old);
    }

    static v3_result V3_API query_interface_controller(void* self, const v3_tuid iid, void** iface) {
        wrap_controller* const c = *static_cast<wrap_controller**>(self);
        if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_plugin_base_iid) ||
                                                v3_tuid_match(iid, v3_edit_controller_iid)) {
            ++c->refcounter;
            *iface = self;

            return V3_OK;
        }
        *iface = nullptr;

        return V3_NO_INTERFACE;
    }

    static uint32_t V3_API ref_controller(void* self) {
        return ++(*static_cast<wrap_controller**>(self))->refcounter;
    }

    static uint32_t V3_API unref_controller(void* self) {
        return --(*static_cast<wrap_controller**>(self))->refcounter;
    }

    static v3_result V3_API initialize(void*, v3_funknown**) { return V3_OK; }
    static v3_result V3_API terminate(void*) { return V3_OK; }

    static v3_result V3_API set_component_state(void* self, v3_bstream** stream) {
        wrap_controller* const c = *static_cast<wrap_controller**>(self);
        if (stream == nullptr) return V3_INVALID_ARG;
        v3_bstream* const s = v3_cpp_obj(stream);
        const std::string state = read_state_stream(stream, s);
        if (!state.empty()) c->plugin->readState(state);

        return V3_OK;
    }

    static v3_result V3_API set_state(void* self, v3_bstream** stream) { return set_component_state(self, stream); }

    static v3_result V3_API get_state(void* self, v3_bstream** stream) {
        wrap_controller* const c = *static_cast<wrap_controller**>(self);
        if (stream == nullptr) return V3_INVALID_ARG;
        v3_bstream* const s = v3_cpp_obj(stream);
        std::string state;
        c->plugin->saveState(&state);
        write_state_stream(stream, s, state);

        return V3_OK;
    }

    static int32_t V3_API get_parameter_count(void* self) {

        return (*static_cast<wrap_controller**>(self))->plugin->params().getParamCount();
    }

    static v3_result V3_API get_parameter_info(void* self, int32_t idx, v3_param_info* info) {
        wrap_controller* const c = *static_cast<wrap_controller**>(self);
        Params& params = c->plugin->params();
        if (idx < 0 || idx >= params.getParamCount()) return V3_INVALID_ARG;
        const Parameter def = params.getParameterInfo(idx);   // a copy, it may change

        std::memset(info, 0, sizeof(*info));
        info->param_id = static_cast<v3_param_id>(idx);
        asciiToUtf16(info->title, def.name.c_str(), 128);
        asciiToUtf16(info->short_title, def.name.c_str(), 128);
        info->step_count = def.isStepped ? static_cast<int32_t>(def.max - def.min) : 0;
        info->default_normalised_value = plainToNormalised(def, def.def);
        info->unit_id = 0;

        uint32_t flags = V3_PARAM_CAN_AUTOMATE;
        const PluginVariantInfo& variant = getPluginDescriptor().variants[c->variantIndex];
        if (isHiddenInVariant(variant, idx)) flags |= V3_PARAM_IS_HIDDEN;
        if (def.isHidden) {
            flags |= V3_PARAM_IS_HIDDEN;
            flags &= ~static_cast<uint32_t>(V3_PARAM_CAN_AUTOMATE);
        }
        info->flags = flags;

        return V3_OK;
    }

    static v3_result V3_API get_parameter_string_for_value(void* self, v3_param_id id, double normalised, v3_str_128 output) {
        wrap_controller* const c = *static_cast<wrap_controller**>(self);
        Params& params = c->plugin->params();
        if ((int)id >= params.getParamCount()) return V3_INVALID_ARG;
        char buf[32];
        c->plugin->valueToText(id, normalisedToPlain(params.getParameter(id), normalised), buf, sizeof(buf));
        asciiToUtf16(output, buf, 128);

        return V3_OK;
    }

    static v3_result V3_API get_parameter_value_for_string(void* self, v3_param_id id, int16_t* input, double* output) {
        wrap_controller* const c = *static_cast<wrap_controller**>(self);
        Params& params = c->plugin->params();
        if ((int)id >= params.getParamCount()) return V3_INVALID_ARG;
        char buf[32];
        utf16ToAscii(buf, input, sizeof(buf));
        *output = plainToNormalised(params.getParameter(id), c->plugin->textToValue(id, buf));

        return V3_OK;
    }

    static double V3_API normalised_parameter_to_plain(void* self, v3_param_id id, double normalised) {
        wrap_controller* const c = *static_cast<wrap_controller**>(self);
        Params& params = c->plugin->params();
        if ((int)id >= params.getParamCount()) return 0.0;

        return normalisedToPlain(params.getParameter(id), normalised);
    }

    static double V3_API plain_parameter_to_normalised(void* self, v3_param_id id, double plain) {
        wrap_controller* const c = *static_cast<wrap_controller**>(self);
        Params& params = c->plugin->params();
        if ((int)id >= params.getParamCount()) return 0.0;

        return plainToNormalised(params.getParameter(id), plain);
    }

    static double V3_API get_parameter_normalised(void* self, v3_param_id id) {
        wrap_controller* const c = *static_cast<wrap_controller**>(self);
        Params& params = c->plugin->params();
        if ((int)id >= params.getParamCount()) return 0.0;

        return plainToNormalised(params.getParameter(id), params.getParam(id));
    }

    static v3_result V3_API set_parameter_normalised(void* self, v3_param_id id, double normalised) {
        wrap_controller* const c = *static_cast<wrap_controller**>(self);
        Params& params = c->plugin->params();
        if ((int)id >= params.getParamCount()) return V3_INVALID_ARG;
        params.setParam(id, normalisedToPlain(params.getParameter(id), normalised));

        return V3_OK;
    }

    static v3_result V3_API set_component_handler(void* self, v3_component_handler** h) {
        wrap_controller* const c = *static_cast<wrap_controller**>(self);
        c->set_handler(h);
        return V3_OK;
    }

    static v3_plugin_view** V3_API create_view(void* self, const char*) {
        wrap_controller* const c = *static_cast<wrap_controller**>(self);
        if (c->viewPtr == nullptr)
            c->viewPtr = new wrap_view(c->plugin);
        else
            ++c->viewPtr->refcounter;

        return reinterpret_cast<v3_plugin_view**>(&c->viewPtr);
    }
};

/****************************************************************
 ** v3_component
 */

struct wrap_component : v3_component_cpp {
    std::atomic_int refcounter{1};
    const int variantIndex;
    IPluginClient* const plugin;
    wrap_processor* processorPtr = nullptr;
    wrap_controller* controllerPtr = nullptr;

    explicit wrap_component(int variant)
        : variantIndex(variant), plugin(createPluginInstance(variant)) {
        query_interface = query_interface_component;
        ref             = ref_component;
        unref           = unref_component;

        base.initialize = initialize;
        base.terminate  = terminate;

        comp.get_controller_class_id = get_controller_class_id;
        comp.set_io_mode             = set_io_mode;
        comp.get_bus_count           = get_bus_count;
        comp.get_bus_info            = get_bus_info;
        comp.get_routing_info        = get_routing_info;
        comp.activate_bus            = activate_bus;
        comp.set_active              = set_active;
        comp.set_state                = component_set_state;
        comp.get_state                = component_get_state;
    }

    ~wrap_component() {
        delete processorPtr;
        delete controllerPtr;
        delete plugin;
    }

    static v3_result V3_API query_interface_component(void* self, const v3_tuid iid, void** iface) {
        wrap_component* const c = *static_cast<wrap_component**>(self);

        if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_plugin_base_iid) ||
                                                    v3_tuid_match(iid, v3_component_iid)) {
            ++c->refcounter;
            *iface = self;

            return V3_OK;
        }

        if (v3_tuid_match(iid, v3_audio_processor_iid)) {
            if (c->processorPtr == nullptr)
                c->processorPtr = new wrap_processor(c->plugin, c->variantIndex);
            else
                ++c->processorPtr->refcounter;
            *iface = &c->processorPtr;

            return V3_OK;
        }

        if (v3_tuid_match(iid, v3_edit_controller_iid)) {
            if (c->controllerPtr == nullptr)
                c->controllerPtr = new wrap_controller(c->plugin, c->variantIndex);
            else
                ++c->controllerPtr->refcounter;
            *iface = &c->controllerPtr;

            return V3_OK;
        }
        *iface = nullptr;

        return V3_NO_INTERFACE;
    }

    static uint32_t V3_API ref_component(void* self) {
        return ++(*static_cast<wrap_component**>(self))->refcounter;
    }

    static uint32_t V3_API unref_component(void* self) {
        wrap_component** const box = static_cast<wrap_component**>(self);
        wrap_component* const c = *box;
        const int rc = --c->refcounter;
        if (rc == 0) { delete c; delete box; return 0; }

        return rc;
    }

    static v3_result V3_API initialize(void*, v3_funknown**) { return V3_OK; }
    static v3_result V3_API terminate(void*) { return V3_OK; }
    static v3_result V3_API get_controller_class_id(void*, v3_tuid) { return V3_NOT_IMPLEMENTED; }
    static v3_result V3_API set_io_mode(void*, int32_t) { return V3_OK; }

    static int32_t V3_API get_bus_count(void*, int32_t mediaType, int32_t direction) {
        const PluginDescriptor& d = getPluginDescriptor();
        if (mediaType == V3_AUDIO) {
            if (direction == V3_INPUT) return d.hasSidechainInput ? 2 : 1;
            return 1;
        }
        if (mediaType == V3_EVENT)
            return (direction == V3_INPUT ? d.wantsMidiInput : d.wantsMidiOutput) ? 1 : 0;

        return 0;
    }

    static v3_result V3_API get_bus_info(void* self, int32_t mediaType, int32_t direction, int32_t idx, v3_bus_info* info) {
        const PluginDescriptor& d = getPluginDescriptor();
        const ChannelLayout layout = currentLayout((*static_cast<wrap_component**>(self))->plugin);
        std::memset(info, 0, sizeof(*info));

        if (mediaType == V3_AUDIO) {
            if (direction == V3_INPUT) {
                if (idx == 0) {
                    info->media_type = V3_AUDIO;
                    info->direction = V3_INPUT;
                    info->channel_count = layout.inputs;
                    asciiToUtf16(info->bus_name, "Audio Input", 128);
                    info->bus_type = V3_MAIN;
                    info->flags = V3_DEFAULT_ACTIVE;

                    return V3_OK;
                }
                if (idx == 1 && d.hasSidechainInput) {
                    info->media_type = V3_AUDIO;
                    info->direction = V3_INPUT;
                    info->channel_count = d.numSidechainChannels;
                    asciiToUtf16(info->bus_name, "Sidechain Input", 128);
                    info->bus_type = V3_AUX;
                    info->flags = 0;

                    return V3_OK;
                }

                return V3_INVALID_ARG;
            }

            if (idx != 0) return V3_INVALID_ARG;
            info->media_type = V3_AUDIO;
            info->direction = V3_OUTPUT;
            info->channel_count = layout.outputs;
            asciiToUtf16(info->bus_name, "Audio Output", 128);
            info->bus_type = V3_MAIN;
            info->flags = V3_DEFAULT_ACTIVE;

            return V3_OK;
        }

        if (mediaType == V3_EVENT) {
            if (idx != 0) return V3_INVALID_ARG;
            if (!(direction == V3_INPUT ? d.wantsMidiInput : d.wantsMidiOutput)) return V3_INVALID_ARG;
            info->media_type = V3_EVENT;
            info->direction = direction;
            info->channel_count = 1;
            asciiToUtf16(info->bus_name, direction == V3_INPUT ? "MIDI Input" : "MIDI Output", 128);
            info->bus_type = V3_MAIN;
            info->flags = V3_DEFAULT_ACTIVE;

            return V3_OK;
        }

        return V3_INVALID_ARG;
    }

    static v3_result V3_API get_routing_info(void*, v3_routing_info*, v3_routing_info*) { return V3_NOT_IMPLEMENTED; }
    static v3_result V3_API activate_bus(void*, int32_t, int32_t, int32_t, v3_bool) { return V3_OK; }
    static v3_result V3_API set_active(void*, v3_bool) { return V3_OK; }

    static v3_result V3_API component_set_state(void* self, v3_bstream** stream) {
        wrap_component* const c = *static_cast<wrap_component**>(self);
        if (stream == nullptr) return V3_INVALID_ARG;
        v3_bstream* const s = v3_cpp_obj(stream);
        const std::string state = read_state_stream(stream, s);
        if (!state.empty()) c->plugin->readState(state);

        return V3_OK;
    }

    static v3_result V3_API component_get_state(void* self, v3_bstream** stream) {
        wrap_component* const c = *static_cast<wrap_component**>(self);
        if (stream == nullptr) return V3_INVALID_ARG;
        v3_bstream* const s = v3_cpp_obj(stream);
        std::string state;
        c->plugin->saveState(&state);
        write_state_stream(stream, s, state);

        return V3_OK;
    }
};

/****************************************************************
 ** v3_plugin_factory
 */

struct wrap_factory : v3_plugin_factory_cpp {
    wrap_factory() {
        query_interface = query_interface_factory;
        ref             = ref_factory;
        unref           = unref_factory;

        v1.get_factory_info = get_factory_info;
        v1.num_classes      = num_classes;
        v1.get_class_info   = get_class_info;
        v1.create_instance  = create_instance;

        v2.get_class_info_2 = get_class_info_2;

        v3.get_class_info_utf16 = get_class_info_utf16;
        v3.set_host_context     = set_host_context;
    }

    static v3_result V3_API query_interface_factory(void* self, const v3_tuid iid, void** iface) {
        if (v3_tuid_match(iid, v3_funknown_iid) || v3_tuid_match(iid, v3_plugin_factory_iid) ||
            v3_tuid_match(iid, v3_plugin_factory_2_iid) || v3_tuid_match(iid, v3_plugin_factory_3_iid)) {
            *iface = self;

            return V3_OK;
        }
        *iface = nullptr;

        return V3_NO_INTERFACE;
    }

    static uint32_t V3_API ref_factory(void*) { return 1; }
    static uint32_t V3_API unref_factory(void*) { return 0; }

    static v3_result V3_API get_factory_info(void*, v3_factory_info* info) {
        const PluginDescriptor& d = getPluginDescriptor();
        std::memset(info, 0, sizeof(*info));
        std::snprintf(info->vendor, sizeof(info->vendor), "%s", d.vendor);
        std::snprintf(info->url, sizeof(info->url), "%s", d.url);
        std::snprintf(info->email, sizeof(info->email), "%s", d.email);
        info->flags = 0x10;

        return V3_OK;
    }

    static int32_t V3_API num_classes(void*) {
        return static_cast<int32_t>(getPluginDescriptor().variants.size());
    }

    static v3_result V3_API get_class_info(void*, int32_t idx, v3_class_info* info) {
        const PluginDescriptor& d = getPluginDescriptor();
        if (idx < 0 || idx >= (int32_t)d.variants.size()) return V3_INVALID_ARG;
        const PluginVariantInfo& v = d.variants[idx];
        std::memset(info, 0, sizeof(*info));
        std::memcpy(info->class_id, v.vst3Uid, sizeof(v3_tuid));
        info->cardinality = 0x7FFFFFFF;
        std::snprintf(info->category, sizeof(info->category), "%s", d.vst3Category);
        std::snprintf(info->name, sizeof(info->name), "%s", v.name);

        return V3_OK;
    }

    static v3_result V3_API get_class_info_2(void*, int32_t idx, v3_class_info_2* info) {
        const PluginDescriptor& d = getPluginDescriptor();
        if (idx < 0 || idx >= (int32_t)d.variants.size()) return V3_INVALID_ARG;
        const PluginVariantInfo& v = d.variants[idx];
        std::memset(info, 0, sizeof(*info));
        std::memcpy(info->class_id, v.vst3Uid, sizeof(v3_tuid));
        info->cardinality = 0x7FFFFFFF;
        std::snprintf(info->category, sizeof(info->category), "%s", d.vst3Category);
        std::snprintf(info->name, sizeof(info->name), "%s", v.name);
        info->class_flags = 0;
        std::snprintf(info->sub_categories, sizeof(info->sub_categories), "%s", d.vst3SubCategories);
        std::snprintf(info->vendor, sizeof(info->vendor), "%s", d.vendor);
        std::snprintf(info->version, sizeof(info->version), "%s", d.version);
        std::snprintf(info->sdk_version, sizeof(info->sdk_version), "%s", d.vst3SdkVersion);

        return V3_OK;
    }

    static v3_result V3_API get_class_info_utf16(void*, int32_t idx, v3_class_info_3* info) {
        const PluginDescriptor& d = getPluginDescriptor();
        if (idx < 0 || idx >= (int32_t)d.variants.size()) return V3_INVALID_ARG;
        const PluginVariantInfo& v = d.variants[idx];
        std::memset(info, 0, sizeof(*info));
        std::memcpy(info->class_id, v.vst3Uid, sizeof(v3_tuid));
        info->cardinality = 0x7FFFFFFF;
        std::snprintf(info->category, sizeof(info->category), "%s", d.vst3Category);
        asciiToUtf16(info->name, v.name, 64);
        info->class_flags = 0;
        std::snprintf(info->sub_categories, sizeof(info->sub_categories), "%s", d.vst3SubCategories);
        asciiToUtf16(info->vendor, d.vendor, 64);
        asciiToUtf16(info->version, d.version, 64);
        asciiToUtf16(info->sdk_version, d.vst3SdkVersion, 64);

        return V3_OK;
    }

    static v3_result V3_API set_host_context(void*, v3_funknown**) { return V3_OK; }

    static v3_result V3_API create_instance(void*, const v3_tuid class_id, const v3_tuid iid, void** instance) {
        const PluginDescriptor& d = getPluginDescriptor();
        int variantIndex = -1;
        for (size_t i = 0; i < d.variants.size(); ++i) {
            if (v3_tuid_match(class_id, reinterpret_cast<const unsigned char*>(d.variants[i].vst3Uid))) { variantIndex = (int)i; break; }
        }
        if (variantIndex < 0) return V3_NO_INTERFACE;

        if (!v3_tuid_match(iid, v3_component_iid) && !v3_tuid_match(iid, v3_funknown_iid))
            return V3_NO_INTERFACE;

        wrap_component** const box = new (std::nothrow) wrap_component*;
        if (box == nullptr) return V3_NOMEM;
        *box = new wrap_component(variantIndex);
        *instance = static_cast<void*>(box);

        return V3_OK;
    }
};

static wrap_factory* gFactory = nullptr;
static int gModuleRefs = 0;

// A host calls entry and exit in pairs, and more than one in a process may do
// so (a plugin which scans for plugins finds itself): the last exit cleans up.
static bool module_enter() {
    ++gModuleRefs;
    if (gFactory == nullptr) gFactory = new wrap_factory();
    return true;
}

static bool module_leave() {
    if (gModuleRefs > 0 && --gModuleRefs == 0) { delete gFactory; gFactory = nullptr; }
    return true;
}

extern "C" {

#if defined(__linux__)
PLUGIN_EXPORT bool ModuleEntry(void*) { return module_enter(); }
PLUGIN_EXPORT bool ModuleExit() { return module_leave(); }
#elif defined(__APPLE__)
PLUGIN_EXPORT bool bundleEntry(void*) { return module_enter(); }
PLUGIN_EXPORT bool bundleExit() { return module_leave(); }
#elif defined(_WIN32)
PLUGIN_EXPORT bool InitDll() { return module_enter(); }
PLUGIN_EXPORT bool ExitDll() { return module_leave(); }
#endif

PLUGIN_EXPORT void* GetPluginFactory() {
    if (gFactory == nullptr) gFactory = new wrap_factory();
    static v3_funknown* factoryPtr;
    factoryPtr = gFactory;

    return &factoryPtr;
}

} // extern "C"
