
/*
 * PluginAPI.h
 *
 * SPDX-License-Identifier: BSD-3-Clause
 * 
 * Copyright (C) 2026 brummer <brummer@web.de>
 */

/**
 * @file PluginAPI.h
 * @brief Format-agnostic plugin interface shared by the VST3/VST2/CLAP wrappers.
 */

#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <cstdio>
#include <cstdlib>
#include <cstddef>
#include <string>
#include <vector>

#include "Parameter.h" // Parameter / Params - already format-agnostic

/**
 * @brief Opaque native window handle.
 *
 * X11 Window (Linux), HWND (Windows), NSView* (macOS). The wrapper never
 * dereferences this itself, it only forwards it to the plugin
 * implementation, which knows what it is.
 */
using WindowHandle = void*;

/**
 * @brief A single raw MIDI event (status/data1/data2), not a structured note event.
 *
 * Covers note on/off, CC, pitch bend, (channel/poly) pressure, program
 * change. sampleOffset is provided by all three formats but the wrappers
 * do not currently split a process() block at each event - timing is
 * block-resolution, buffer state in processMidiIn() and consume it in the
 * following process() call.
 */
struct MidiEvent {
    uint32_t sampleOffset = 0; ///< Sample offset of the event within the current block.
    uint8_t  data[3] = {0, 0, 0}; ///< Raw MIDI bytes (status, data1, data2).
    uint8_t  size = 0; ///< Number of valid bytes in data[] (1-3).
};

/**
 * @brief Host transport at the start of the current block.
 *
 * Each has* flag tells whether the host provided the value.
 */
struct TransportInfo {
    bool valid = false;        ///< The host delivered transport information.
    bool playing = false;
    bool hasTempo = false;
    bool hasPosition = false;
    bool hasTimeSig = false;
    double tempo = 120.0;      ///< Quarter notes per minute.
    double position = 0.0;     ///< Song position in quarter notes.
    int numerator = 4;
    int denominator = 4;
};

/**
 * @brief One independently instantiable plugin variant.
 *
 * A "variant" shares the same engine/GUI class but e.g. runs in a
 * different processing mode. A plugin without such variants simply
 * declares exactly one entry.
 */
struct PluginVariantInfo {
    const char* id;                  ///< Stable, unique id, e.g. "com.vendor.PluginName.Variant"; used as-is as the CLAP plugin id.
    const char* name;                ///< Display name.
    const char* description;         ///< Short one-liner.
    uint8_t     vst3Uid[16] = {0};   ///< 16 raw bytes for the VST3 class_id; leave as {0} for CLAP-only plugins.
    int32_t     vst2UniqueId = 0;    ///< Classic VST2 FourCC unique id.
    std::vector<int> hiddenParams;   ///< Parameter indices hidden from the host in this variant (have no effect in this mode).
};

/**
 * @brief Channel counts of the main input and output bus.
 */
struct ChannelLayout {
    int inputs = 0;
    int outputs = 0;
};

/**
 * @brief Static, format-agnostic description of the plugin, filled in once by the plugin implementation.
 */
struct PluginDescriptor {
    const char* vendor; ///< Vendor/company name.
    const char* url;    ///< Vendor or plugin URL.
    const char* email;  ///< Support/contact email.

    const char* vst3Category;       ///< e.g. "Audio Module Class".
    const char* vst3SubCategories;  ///< e.g. "Fx|EQ".
    const char* vst3SdkVersion;     ///< e.g. "VST 3.7.9".

    const char* const* clapFeature; ///< NULL-terminated static array of CLAP plugin features.

    const char* version; ///< Plugin version string.

    int numInputChannels = 2;  ///< Fixed input channel count of the single main audio bus (1 = mono, 2 = stereo).
    int numOutputChannels = 2; ///< Fixed output channel count of the single main audio bus (1 = mono, 2 = stereo).

    /**
     * @brief Layouts the host may switch to, besides the one above (which is the
     * default). Stereo (2) and quad (4) channels. Empty: fixed. VST3 only.
     * process() gets the channel counts of the layout in use.
     */
    std::vector<ChannelLayout> channelLayouts;

    bool hasSidechainInput = false;  ///< Opt in to receive a sidechain input bus.
    int numSidechainChannels = 2;    ///< Fixed input channel count of the sidechain input bus.

    bool wantsMidiInput = false;  ///< Opt in to receive a MIDI input port.
    bool wantsMidiOutput = false; ///< Opt in to expose a MIDI output port.

    std::vector<PluginVariantInfo> variants; ///< At least 1 entry.
};

/**
 * @brief Interface every plugin implements exactly once, shared by all format wrappers (VST3, VST2, CLAP, ...).
 */
class IPluginClient {
public:
    virtual ~IPluginClient() = default;

    /** @brief The layout the host has picked, 0/0 while it is the default one. */
    ChannelLayout channelLayout{};

    /**
     * @brief Initialize the audio engine.
     * @param sampleRate Sample rate in Hz.
     * @param priority Requested processing thread priority (host/OS specific).
     * @param policy Requested processing thread scheduling policy (host/OS specific).
     */
    virtual void initEngine(uint32_t sampleRate, int32_t priority, int32_t policy) = 0;

    /**
     * @brief Select the active plugin variant.
     *
     * Called on creation and again on every setup/activate, so the engine
     * knows which variant is currently active.
     * @param variantIndex Index into PluginDescriptor::variants.
     */
    virtual void selectVariant(int variantIndex) = 0;

    /**
     * @brief Get the plugin's reported processing latency.
     * @return Latency in samples.
     */
    virtual uint32_t getLatencySamples() const = 0;

    /**
     * @brief Tell the host that getLatencySamples() has a new value.
     *
     * For a plugin whose latency changes while it runs. Call it from any thread
     * except the realtime thread. The format wrapper sets the callback, until
     * then (and for a plugin that never calls it) nothing happens.
     */
    void notifyLatencyChanged() {
        std::function<void()> cb;
        { std::lock_guard<std::mutex> l(latMtx_); cb = latCb_; }
        if (cb) cb();
    }

    /**
     * @brief Tell the host that the parameters changed what they look like (name,
     * range, hidden, see Params::setParamInfo): the host reads them again.
     * The number of parameters stays. Call it from the main thread of the host,
     * for example when a state was loaded. Nothing happens until the wrapper
     * has set the callback.
     */
    void notifyParametersChanged() {
        std::function<void()> cb;
        { std::lock_guard<std::mutex> l(parMtx_); cb = parCb_; }
        if (cb) cb();
    }

    /** @brief Used by the format wrappers, not by the plugin. */
    void setParametersChangedCallback(std::function<void()> cb) {
        std::lock_guard<std::mutex> l(parMtx_);
        parCb_ = std::move(cb);
    }

    /** @brief Used by the format wrappers, not by the plugin. */
    void setLatencyChangedCallback(std::function<void()> cb) {
        std::lock_guard<std::mutex> l(latMtx_);
        latCb_ = std::move(cb);
    }

    /**
     * @brief Host transport for the upcoming block.
     *
     * Called on the realtime thread once per block, before processMidiIn()
     * and process(). The default ignores it.
     */
    virtual void setTransport(const TransportInfo& /*transport*/) {}

    /**
     * @brief Process one block of audio, in place capable.
     * @param nframes Number of sample frames to process.
     * @param inputs Array of input channel pointers, numInputs entries.
     * @param numInputs Number of input channels; matches PluginDescriptor::numInputChannels.
     *        may additionally carry numSidechainChannels.
     * @param outputs Array of output channel pointers, numOutputs entries.
     * @param numOutputs Number of output channels; matches PluginDescriptor::numOutputChannels.
     */
    virtual void process(uint32_t nframes, float* const* inputs, uint32_t numInputs,
                                            float* const* outputs, uint32_t numOutputs) = 0;

    /**
     * @brief Deliver buffered MIDI input events for the upcoming process() block.
     *
     * Only called if PluginDescriptor::wantsMidiInput is set. Called once
     * per process() block, right before process(), with every MIDI input
     * event collected during this block (raw MIDI - status/data1/data2,
     * see MidiEvent). Buffer note/CC state here and consume it during the
     * following process() call - timing is block-resolution, not
     * sample-accurate.
     * @param events Array of MIDI events for this block.
     * @param numEvents Number of entries in events.
     */
    virtual void processMidiIn(const MidiEvent* /*events*/, uint32_t /*numEvents*/) {}

    /**
     * @brief Collect buffered MIDI output events for the block just processed.
     *
     * Only called if PluginDescriptor::wantsMidiOutput is set.
     * @param outEvents Buffer to write output events into.
     * @param maxEvents Capacity of outEvents.
     * @return Number of events written to outEvents.
     */
    virtual uint32_t processMidiOut(MidiEvent* /*outEvents*/, uint32_t /*maxEvents*/) { return 0; }

    /**
     * @brief Access the plugin's parameter set.
     * @return Reference to the plugin's Params.
     */
    virtual Params& params() = 0;

    /**
     * @brief Notification hook called right after a parameter value was applied due to host/user automation.
     *
     * This is where any plugin-specific side-effect logic belongs.
     * @param id Parameter id.
     * @param value New parameter value.
     */
    virtual void onParameterChanged(int /*id*/, double /*value*/) {}

    /**
     * @brief Format a parameter value as display text.
     *
     * Default implementation formats as "%.2f".
     * @param id Parameter id.
     * @param value Value to format.
     * @param out Destination buffer.
     * @param outSize Size of out in bytes.
     */
    virtual void valueToText(int /*id*/, double value, char* out, size_t outSize) const {
        std::snprintf(out, outSize, "%.2f", value);
    }

    /**
     * @brief Parse display text back into a parameter value.
     *
     * Default implementation uses atof().
     * @param id Parameter id.
     * @param text Text to parse.
     * @return Parsed value.
     */
    virtual double textToValue(int /*id*/, const char* text) const {
        return std::atof(text);
    }

    /**
     * @brief Restore plugin state from a serialized string.
     * @param state Serialized state, as previously produced by saveState().
     */
    virtual void readState(const std::string& state) = 0;

    /**
     * @brief Serialize the current plugin state.
     * @param state Output parameter receiving the serialized state.
     */
    virtual void saveState(std::string* state) = 0;

    /**
     * @brief Open the GUI as its own top-level window without a host parent.
     */
    virtual void startGui() = 0;

    /**
     * @brief Open the GUI embedded into a host window.
     * @param parent Native host window handle to embed into.
     */
    virtual void startGui(WindowHandle parent) = 0;

    /**
     * @brief Show the GUI.
     */
    virtual void showGui() = 0;

    /**
     * @brief Hide the GUI.
     */
    virtual void hideGui() = 0;

    /**
     * @brief Tear down and close the GUI.
     */
    virtual void quitGui() = 0;

    /**
     * @brief Reparent the GUI to a different host window.
     * @param parent Native host window handle.
     */
    virtual void setParent(WindowHandle parent) = 0;

    /**
     * @brief Get the current GUI size.
     * @param width Output parameter receiving the width in pixels.
     * @param height Output parameter receiving the height in pixels.
     */
    virtual void getGuiSize(int& width, int& height) const = 0;

    /**
     * @brief Request a new GUI size.
     * @param width Requested width in pixels.
     * @param height Requested height in pixels.
     * @return true if the resize was applied, false if not possible.
     */
    virtual bool resizeGui(int width, int height) = 0;

    /**
     * @brief Apply an optional HiDPI GUI scale factor.
     *
     * Default implementation reports "not supported".
     * @param scale Requested scale factor.
     * @return true if the scale was applied, false if not supported.
     */
    virtual bool setGuiScale(double /*scale*/) { return false; }

private:
    std::mutex latMtx_;
    std::function<void()> latCb_;
    std::mutex parMtx_;
    std::function<void()> parCb_;
};

/**
 * @brief Get the plugin's static descriptor.
 *
 * Implemented once per plugin, e.g. in PluginClient.cc.
 * @return Reference to the plugin's PluginDescriptor.
 */
const PluginDescriptor& getPluginDescriptor();

/**
 * @brief Create a new plugin engine instance.
 *
 * Implemented once per plugin, e.g. in PluginClient.cc.
 * @param variantIndex Index into PluginDescriptor::variants for the variant to instantiate.
 * @return Newly created IPluginClient instance; ownership passes to the caller.
 */
IPluginClient* createPluginInstance(int variantIndex);
