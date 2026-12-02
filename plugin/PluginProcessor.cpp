// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Anthony Charretier
#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "audio/CheckedWavStream.h"

using namespace grmg;

// ================================================================== the processor
// the main output, and one output per guitar slot (off until the host enables it)
juce::AudioProcessor::BusesProperties GRMGuitarProcessor::buses()
{
	auto b = BusesProperties().withOutput("Output", juce::AudioChannelSet::stereo(), true);
	for (int g = 0; g < MAX_GUITARS; ++g)
		b = b.withOutput("Guitar " + juce::String(g + 1), juce::AudioChannelSet::stereo(), false);
	return b;
}

GRMGuitarProcessor::GRMGuitarProcessor() : AudioProcessor(buses()), params(*this, nullptr, "GRMGuitar", createLayout())
{
	for (int g = 0; g < MAX_GUITARS; ++g)
		tracks[(size_t)g] = std::make_unique<GuitarTrack>(params, g);
	limiterGain.fill(1.0f);
	solver.startThread();
}

GRMGuitarProcessor::~GRMGuitarProcessor()
{
	solver.stopThread(4000);
	if (exportThread.joinable())
		exportThread.join();
}

namespace
{
	// a level meter's peak, raised by the audio thread to the highest since the interface last took it
	void raisePeak(std::atomic<float> &peak, float value)
	{
		float was = peak.load();
		while (value > was && !peak.compare_exchange_weak(was, value))
		{
		}
	}
} // namespace

juce::AudioProcessorValueTreeState::ParameterLayout GRMGuitarProcessor::createLayout()
{
	using namespace juce;
	std::vector<std::unique_ptr<RangedAudioParameter>> p;
	String prefix, idPrefix; // the guitar the next parameters belong to ("G2 ", "g2_"; empty for guitar 1)
	// centre: the value at the middle of the slider (0: linear)
	auto real = [&](const String &id, const String &name, float lo, float hi, float def, float centre = 0.0f, float step = 0.0f)
	{
		NormalisableRange<float> r(lo, hi, step);
		if (centre > lo && centre < hi)
			r.setSkewForCentre(centre);
		const int decimals = hi - lo > 50 ? 0 : hi - lo > 5 ? 1
															: 2;
		p.push_back(std::make_unique<AudioParameterFloat>(
			ParameterID{idPrefix + id, 1}, prefix + name, r, def,
			AudioParameterFloatAttributes().withStringFromValueFunction([decimals](float v, int)
																		{ return String(v, decimals); })));
	};
	auto flag = [&](const String &id, const String &name, bool def)
	{
		p.push_back(std::make_unique<AudioParameterBool>(ParameterID{idPrefix + id, 1}, prefix + name, def));
	};
	auto choice = [&](const String &id, const String &name, const StringArray &c, int def)
	{
		p.push_back(std::make_unique<AudioParameterChoice>(ParameterID{idPrefix + id, 1}, prefix + name, c, def));
	};
	for (int g = 0; g < MAX_GUITARS; ++g)
	{
		prefix = g == 0 ? String() : "G" + String(g + 1) + " ";
		idPrefix = g == 0 ? String() : "g" + String(g + 1) + "_";
		// strings
		// the tuning: one of the list, or Custom (each open string's note, below)
		StringArray tunings = ui::namesOf(TUNINGS);
		tunings.add("Custom");
		choice("tuning", "Tuning", tunings, 0);
		StringArray notes;
		for (int m = OPEN_NOTE_LOWEST; m <= OPEN_NOTE_HIGHEST; ++m)
			notes.add(note_name(m));
		for (int i = 0; i < NUM_STRINGS; ++i)
			choice(OPEN_NOTE_PARAMS[i], "String " + String(NUM_STRINGS - i) + " open note", notes, TUNINGS[0].midi[i] - OPEN_NOTE_LOWEST);
		// the set of strings (Automatic: nickel under a magnetic pickup, bronze otherwise) and the scale they span
		StringArray sets = ui::namesOf(STRING_SETS);
		sets.insert(STRING_SET_AUTOMATIC, "Automatic");
		choice("string_set", "String set", sets, STRING_SET_AUTOMATIC);
		real("scale_mm", "Scale length (mm)", (float)SCALE_MM_MIN, (float)SCALE_MM_MAX, (float)SCALE_MM_DEFAULT, 0.0f, 1.0f);
		real("string_age", "String age (0 new, 1 played)", 0.0f, 1.0f, 0.0f);
		real("brightness", "Brightness", 0.0f, 1.0f, 0.6f);
		real("core", "Wound core", 0.2f, 1.0f, 0.45f);
		flag("stiff", "Stiff strings", true);
		// attack
		choice("attack", "Attack", StringArray{"Pick", "Fingers"}, 0);
		real("pluck", "Pluck point", 0.05f, 0.5f, 0.22f);
		real("force", "Pluck force (N)", 0.3f, 6.0f, 2.0f, 1.5f);
		real("pick", "Pick (mm)", 0.4f, 1.5f, 0.71f);
		// palm
		real("palm_mm", "Palm from bridge (mm)", 5.0f, 80.0f, 30.0f);
		real("palm_intensity", "Palm pressure (0: lifted)", 0.0f, 4.0f, 1.0f, 0.3f);
		flag("live_palm", "Palm mute (live)", false);
		// body
		real("body_size", "Body size", 0.8f, 1.25f, 1.0f);
		real("top_mm", "Top (mm)", 2.0f, 4.0f, 2.8f);
		real("coupling", "Air / top coupling", 0.1f, 0.6f, 0.35f);
		real("braces_g", "Braces (g)", 10.0f, 200.0f, 64.0f, 64.0f, 1.0f);
		real("body_q", "Body resonance (Q)", 10.0f, 150.0f, 50.0f, 50.0f, 1.0f);
		real("body_amount", "Body", 0.0f, 1.0f, 0.85f);
		choice("wood", "Wood", ui::namesOf(WOODS), 0);
		real("density_pct", "Wood density (% of the species)", -30.0f, 30.0f, 0.0f, 0.0f, 1.0f);
		real("hollow", "Body: solid (0) to hollow (1)", 0.0f, 1.0f, 1.0f);
		// sensor
		choice("sensor", "Sensor", StringArray{"Microphone (body and room)", "Magnetic pickup", "Piezo under the saddle", "Three pickups (HSS)"}, 0);
		real("pickup_mm", "Pickup from the saddle (mm)", 20.0f, 200.0f, 100.0f, 0.0f, 1.0f);
		real("pickup_height_mm", "Pickup height under the strings (mm)", 1.5f, 8.0f, 3.0f, 0.0f, 0.1f);
		choice("pickup_type", "Pickup", ui::namesOf(PICKUP_TYPES), 0);
		real("cable_pf", "Cable (pF)", 100.0f, 1500.0f, 500.0f, 500.0f, 10.0f);
		// sensor 3: three pickups (HSS), each with its own switch, the bridge may be split
		flag("pickup_bridge_on", "Bridge pickup", true);
		flag("pickup_middle_on", "Middle pickup", false);
		flag("pickup_neck_on", "Neck pickup", false);
		flag("pickup_bridge_split", "Bridge split to single", false);
		choice("pickup_bridge_type", "Bridge pickup type", ui::namesOf(PICKUP_TYPES), 1); // humbucker-like by default
		choice("pickup_middle_type", "Middle pickup type", ui::namesOf(PICKUP_TYPES), 0);
		choice("pickup_neck_type", "Neck pickup type", ui::namesOf(PICKUP_TYPES), 0);

		// the amplifier: the rig, each channel's voicing and knobs, the overdrive pedal, the cabinet
		flag("amp_on", "Amp", false);
		for (const auto &channel : AMP_CHANNELS)
		{
			const auto &knobs = models::AmpSettings{}.*channel.channel;
			choice(channel.voicing, String(channel.label) + "amp", ui::namesOf(AMP_VOICINGS), knobs.voicing);
			for (const auto &t : AMP_CHANNEL_TUNABLES)
				real(String(amp_channel_id(channel, t.id)), String(channel.label) + t.name, t.lo, t.hi, (float)(knobs.*t.field), t.centre);
		}
		flag("amp_od_on", "Overdrive", false);
		for (const auto &t : OVERDRIVE_TUNABLES)
			real(t.id, t.name, t.lo, t.hi, (float)(models::OverdriveSettings{}.*t.field), t.centre);
		choice("amp_cab", "Cabinet", ui::namesOf(CABINETS), models::CabinetSettings{}.kind);
		for (const auto &t : CABINET_TUNABLES)
			real(t.id, t.name, t.lo, t.hi, (float)(models::CabinetSettings{}.*t.field), t.centre);
		for (const auto &t : AMP_TUNABLES)
			real(t.id, t.name, t.lo, t.hi, (float)(models::AmpSettings{}.*t.field), t.centre);

		// acoustic feedback (larsen)
		real("feedback_amount", "Feedback intensity", 0.0f, 1.0f, 0.0f);
		real("feedback_distance", "Amp distance (m)", 0.2f, 4.0f, 1.0f, 1.0f, 0.05f);
		choice("feedback_target", "Feedback harmonic", StringArray{"Auto (acoustic phase)", "Fundamental (1st)", "Octave (2nd)", "5th (3rd)", "Double Octave (4th)"}, 0);
		flag("sympathy", "Sympathetic strings", true);
		// room
		flag("room_on", "Room", true);
		choice("room_size", "Room size", ui::namesOf(ROOMS), 1);
		choice("room_material", "Walls", ui::namesOf(MATERIALS), 4);
		real("room_distance", "Listener (m)", 0.3f, 6.0f, 1.0f, 1.5f);
		// player
		flag("human", "Human feel", true);
		real("human_amount", "Looseness (1: default)", 0.0f, 3.0f, 1.0f, 1.0f);
		real("swing_cm", "Arm swing (cm)", 4.0f, 20.0f, 7.0f);
		real("feel_depth", "Accents of the bar (1: default)", 0.0f, 2.0f, 1.0f);
		real("imperfection", "Imperfection", 0.0f, 1.0f, 0.2f);
		real("palm_coupling", "Palm against the accents", -1.0f, 1.0f, 0.0f);
		flag("finger_noises", "Finger noises", true);
		real("finger_force", "Finger force (N)", 0.1f, 2.0f, 0.6f, 0.6f);
		for (const auto &t : HAND_TUNABLES)
			real(t.id, t.name, t.lo, t.hi, (float)(models::Settings{}.*t.field), t.centre);
		for (const auto &t : VOICE_TUNABLES)
			real(t.id, t.name, t.lo, t.hi, (float)(models::Voicing{}.*t.field), t.centre);
		// mixer strip
		real("mix_gain", "Gain (dB)", -24.0f, 24.0f, 0.0f, 0.0f, 0.1f);
		real("mix_level", "Level", 0.0f, 2.0f, 1.0f, 1.0f);
		real("mix_pan", "Pan", -1.0f, 1.0f, 0.0f);
		flag("mix_mute", "Mute", false);
		flag("mix_solo", "Solo", false);
		choice("mix_out", "Output", StringArray{"Main", "Own output"}, 0);
	}
	prefix = idPrefix = String();
	// the plugin
	real("volume", "Volume", 0.0f, 2.0f, 1.0f, 1.0f);
	choice("midi_strings", "MIDI to strings", StringArray{"Lowest fret", "Channel = string"}, 0);
	choice("midi_route", "MIDI to guitars", StringArray{"Selected guitar", "Channel = guitar"}, 0);
	// MPE (ROLI Seaboard): Glide bends, Press sets the level, Slide (CC 74) drives the amp
	flag("mpe_on", "MPE expression (Seaboard)", true);
	choice("mpe_bend_range", "MPE pitch bend range (match the controller)", StringArray{"2 semitones", "12 semitones", "24 semitones", "48 semitones"}, 3);
	real("mpe_press", "Press to volume (0: off; 0.55: 45% floor)", 0.0f, 1.0f, 0.55f);
	real("mpe_slide_db", "Slide to amp drive (dB; 0: off; needs the amp on)", 0.0f, 36.0f, 24.0f, 0.0f, 0.5f);
	real("mpe_vel_floor", "Minimum velocity", 0.0f, 0.8f, 0.24f);
	flag("loop", "Loop the roll", true);
	flag("follow_host", "Follow the host", true);
	choice("midi_mode", "MIDI keys", StringArray{"Play notes", "Play patterns"}, 0);
	flag("follow_playhead", "Roll follows the playhead", true);
	flag("ghosts", "Show the other guitars", true);
	flag("audition", "Hear the notes written", true);
	real("tempo", "Tempo (standalone)", 40.0f, 220.0f, 90.0f, 1.0f, 1.0f);
	return {p.begin(), p.end()};
}

// ================================================================== guitars
void GRMGuitarProcessor::selectGuitar(int g)
{
	g = juce::jlimit(0, guitarCount.load() - 1, g);
	if (g == selected.load())
		return;
	selected.store(g);
	guitarVersion.fetch_add(1);
	solver.notify();
}

void GRMGuitarProcessor::addGuitar()
{
	const int count = guitarCount.load();
	if (count >= MAX_GUITARS)
		return;
	// a fresh slot: its parameters at their defaults, one empty pattern
	for_each_guitar_param([&](const std::string &id)
						  {
		if (auto *p = params.getParameter(GuitarTrack::paramId(count, id)))
			p->setValueNotifyingHost(p->getDefaultValue()); });
	grmg::Song empty;
	empty.bars = 4;
	empty.key = getPersistentSongKey();
	empty.scale = getPersistentSongScale();
	tracks[(size_t)count]->setPatterns({empty}, 0);
	setPresetName(count, {});
	guitarCount.store(count + 1);
	selected.store(count);
	guitarVersion.fetch_add(1);
	solver.notify();
}

void GRMGuitarProcessor::removeGuitar(int g)
{
	const int count = guitarCount.load();
	if (count <= 1 || g < 0 || g >= count)
		return;
	// the guitars after it move down one slot: their settings and patterns with them
	for (int k = g; k + 1 < count; ++k)
		copySlot(k + 1, k);
	guitarCount.store(count - 1);
	selected.store(juce::jmin(selected.load(), count - 2));
	guitarVersion.fetch_add(1);
	solver.notify();
}

void GRMGuitarProcessor::duplicateGuitar(int g)
{
	const int count = guitarCount.load();
	if (count >= MAX_GUITARS || g < 0 || g >= count)
		return;
	// the guitars after it move up one slot, the copy goes right after it
	for (int k = count; k > g + 1; --k)
		copySlot(k - 1, k);
	copySlot(g, g + 1);
	guitarCount.store(count + 1);
	selected.store(g + 1);
	guitarVersion.fetch_add(1);
	solver.notify();
}

void GRMGuitarProcessor::copySlot(int from, int to)
{
	for_each_guitar_param([&](const std::string &id)
						  {
		auto *target = params.getParameter(GuitarTrack::paramId(to, id));
		auto *source = params.getParameter(GuitarTrack::paramId(from, id));
		if (target && source)
			target->setValueNotifyingHost(source->getValue()); });
	tracks[(size_t)to]->setPatterns(tracks[(size_t)from]->getPatterns(), tracks[(size_t)from]->getEditingPattern());
	setPresetName(to, getPresetName(from));
}

juce::String GRMGuitarProcessor::getGuitarName(int g) const { return "Guitar " + juce::String(g + 1); }

// ================================================================== presets
grmg::models::Preset GRMGuitarProcessor::capturePreset(int g, const std::string &name) const
{
	grmg::models::Preset preset;
	preset.name = name;
	preset.category = ui::PRESET_CUSTOM_CATEGORY;
	for_each_guitar_param([&](const std::string &id)
						  {
		if (is_mixer_param(id))
			return;
		if (auto *p = params.getParameter(GuitarTrack::paramId(g, id)))
			preset.values[id] = p->convertFrom0to1(p->getValue()); });
	return preset;
}

void GRMGuitarProcessor::applyPreset(int g, const grmg::models::Preset &preset)
{
	if (g < 0 || g >= guitarCount.load())
		return;
	for_each_guitar_param([&](const std::string &id)
						  {
		if (is_mixer_param(id))
			return;
		auto *p = params.getParameter(GuitarTrack::paramId(g, id));
		if (p == nullptr)
			return;
		const auto value = preset.values.find(id);
		const float target = value == preset.values.end() ? p->getDefaultValue() : p->convertTo0to1(value->second);
		if (std::abs(target - p->getValue()) > 1e-7f)
		{
			p->beginChangeGesture();
			p->setValueNotifyingHost(target);
			p->endChangeGesture();
		} });
	setPresetName(g, preset.name);
	solver.notify();
}

juce::String GRMGuitarProcessor::getPresetName(int g) const
{
	std::lock_guard<std::mutex> lock(presetLock);
	return g >= 0 && g < MAX_GUITARS ? presetNames[(size_t)g] : juce::String();
}

void GRMGuitarProcessor::setPresetName(int g, const juce::String &name)
{
	std::lock_guard<std::mutex> lock(presetLock);
	if (g >= 0 && g < MAX_GUITARS)
		presetNames[(size_t)g] = name;
}

// ================================================================== the roll of the selected guitar
void GRMGuitarProcessor::setSong(const grmg::Song &s)
{
	current().setSong(s);
	solver.notify();
}

void GRMGuitarProcessor::addPattern(bool duplicate)
{
	current().addPattern(duplicate);
	solver.notify();
}

void GRMGuitarProcessor::deletePattern()
{
	current().deletePattern();
	solver.notify();
}

void GRMGuitarProcessor::addToGuitar(int g, const grmg::Song &items)
{
	if (g < 0 || g >= guitarCount.load())
		return;
	auto &t = *tracks[(size_t)g];
	auto song = t.getSong();
	for (auto n : items.notes)
	{
		n.selected = false;
		song.notes.push_back(n);
	}
	for (auto st : items.strums)
	{
		st.selected = false;
		song.strums.push_back(st);
	}
	song.sort();
	t.setSong(song);
	solver.notify();
}

void GRMGuitarProcessor::copyPattern()
{
	const auto text = juce::String(current().getSong().to_text());
	{
		std::lock_guard<std::mutex> lock(clipLock);
		copiedPattern = text;
	}
	juce::SystemClipboard::copyTextToClipboard(text); // another instance can paste it too
}

bool GRMGuitarProcessor::pastePattern()
{
	juce::String text = juce::SystemClipboard::getTextFromClipboard();
	if (!text.startsWith("grm-guitar-roll"))
	{
		std::lock_guard<std::mutex> lock(clipLock);
		text = copiedPattern;
	}
	grmg::Song s;
	if (text.isEmpty() || !s.from_text(text.toStdString()))
		return false;
	for (auto &n : s.notes)
		n.selected = false;
	for (auto &t : s.strums)
		t.selected = false;
	const auto cur = current().getSong();
	if (s.key == 0 && cur.key != 0)
		s.key = cur.key;
	if (s.scale == 0 && cur.scale != 0)
		s.scale = cur.scale;
	current().insertPattern(s);
	solver.notify();
	return true;
}

bool GRMGuitarProcessor::hasCopiedPattern() const
{
	std::lock_guard<std::mutex> lock(clipLock);
	return copiedPattern.isNotEmpty();
}

void GRMGuitarProcessor::newTake()
{
	seed.store((unsigned)juce::Random::getSystemRandom().nextInt(1 << 30) + 1u);
	solver.notify();
}

void GRMGuitarProcessor::setInternalPlaying(bool on)
{
	if (on && !internalPlaying.load())
		internalSeek.store(0.0);
	internalPlaying.store(on);
}

int GRMGuitarProcessor::getOpenMidi(int i) const
{
	return current().openNotes()[(size_t)juce::jlimit(0, NUM_STRINGS - 1, i)];
}

juce::String GRMGuitarProcessor::getStatus() const
{
	if (exporting.load())
		return "Rendering the song to a WAV file...";
	{
		std::lock_guard<std::mutex> lock(exportLock);
		if (exportResult.isNotEmpty())
			return exportResult;
	}
	if (sampleRate.load() <= 0)
		return "Waiting for the audio device";
	if (solving.load())
		return solvedStage.load() >= 1 ? "Solving the palm and the room networks..." : "Solving the networks...";
	return "Networks solved";
}

// ================================================================== export: every guitar, mixed
void GRMGuitarProcessor::exportSong(const juce::File &file)
{
	if (exporting.exchange(true))
		return;
	if (exportThread.joinable())
		exportThread.join();
	struct Part
	{
		models::Settings settings;
		grmg::Song song;
		float gain, pan;
		int index;
	};
	std::vector<Part> parts;
	bool solo = false;
	for (int g = 0; g < guitarCount.load(); ++g)
		solo |= tracks[(size_t)g]->param("mix_solo") > 0.5f;
	for (int g = 0; g < guitarCount.load(); ++g)
	{
		const auto &t = *tracks[(size_t)g];
		if (t.param("mix_mute") > 0.5f || (solo && t.param("mix_solo") < 0.5f))
			continue;
		parts.push_back({t.readSettings(), t.getSong(), dbToGain(t.param("mix_gain")) * t.param("mix_level"), t.param("mix_pan"), g});
	}
	const double tempo = currentTempo.load();
	const unsigned sd = seed.load();
	exportThread = std::thread([this, parts, tempo, sd, file]
							   {
			juce::String result;
			try {
				if (parts.empty()) throw std::runtime_error("No audible guitars to export");
				const double sr = 48000.0;
				std::array<std::vector<double>, 2> mix;
				for (const auto& part : parts) {
					auto model = std::make_shared<grmg::Model>();
					model->solve(part.settings, sr, nullptr, true);
					grmg::Compiler compiler;
					models::CompileOptions o;
					o.tempo = tempo;
					o.seed = sd + 7919u * (unsigned)part.index;
					auto perf = compiler.compile(part.song, model, o);
					// on the heap: the engine (about 800 KB) is larger than a macOS thread's 512 KB stack
					auto engine = std::make_unique<grmg::Engine>();
					auto &e = *engine;
					e.prepare(sr);
					e.set_model(model.get());
					e.set_performance(perf.get());
					models::Transport tr;
					tr.playing = true;
					tr.loop = false;
					tr.beats_per_sample = tempo / 60.0 / sr;
					const size_t total = (size_t)((part.song.length_beats() * 60.0 / tempo + 4.0) * sr);
					std::vector<float> out(total, 0.0f), heard(total, 0.0f);
					for (size_t pos = 0; pos < total; pos += 512) {
						tr.beat = (double)pos * tr.beats_per_sample;
						e.render(out.data() + pos, (int)std::min<size_t>(512, total - pos), tr, heard.data() + pos);
					}
					const auto stereo = grmg::sensor_output(std::vector<double>(out.begin(), out.end()),
						std::vector<double>(heard.begin(), heard.end()), *model);
					const double l = std::min(1.0, 1.0 - part.pan) * part.gain, r = std::min(1.0, 1.0 + part.pan) * part.gain;
					for (int ch = 0; ch < 2; ++ch) {
						auto& m = mix[(size_t)ch];
						if (m.size() < stereo[(size_t)ch].size()) m.resize(stereo[(size_t)ch].size(), 0.0);
						for (size_t t = 0; t < stereo[(size_t)ch].size(); ++t) m[t] += (ch ? r : l) * stereo[(size_t)ch][t];
					}
				}
				double peak = 1e-12;
				for (const auto& c : mix)
					for (double v : c) peak = std::max(peak, std::abs(v));
				juce::AudioBuffer<float> buf(2, (int)mix[0].size());
				for (int ch = 0; ch < 2; ++ch)
					for (int t = 0; t < buf.getNumSamples(); ++t) buf.setSample(ch, t, (float)(mix[(size_t)ch][(size_t)t] / peak * 0.89));
				juce::TemporaryFile temporary(file);
				{
					// Unbuffered writes also report short writes while finalizing the header.
					juce::FileOutputStream output(temporary.getFile(), 0);
					if (!output.openedOk()) throw std::runtime_error("Could not open temporary WAV");

					bool writeFailed = false;
					std::unique_ptr<juce::OutputStream> stream = std::make_unique<CheckedWavStream>(output, writeFailed);
					juce::WavAudioFormat wav;
					auto writer = wav.createWriterFor(stream, juce::AudioFormatWriterOptions{}.withSampleRate(sr).withNumChannels(2).withBitsPerSample(24));
					if (!writer || !writer->writeFromAudioSampleBuffer(buf, 0, buf.getNumSamples()))
						throw std::runtime_error("Could not write WAV data");

					writer.reset();
					output.flush();
					if (writeFailed || output.getStatus().failed()) throw std::runtime_error("Could not finalize WAV data");
				}
				if (!temporary.overwriteTargetFileWithTemporary()) throw std::runtime_error("Could not replace destination WAV");
				result = "Exported " + file.getFileName();
			}
			catch (const std::exception& ex) {
				result = juce::String("Export failed: ") + ex.what();
			}
			{
				std::lock_guard<std::mutex> lock(exportLock);
				exportResult = result;
			}
			exporting.store(false); });
}

// ================================================================== audio
void GRMGuitarProcessor::prepareToPlay(double sr, int samplesPerBlock)
{
	for (auto &t : tracks)
		t->prepare(sr, samplesPerBlock);
	for (auto &r : rooms)
	{
		r.conv = std::make_unique<juce::dsp::Convolution>(juce::dsp::Convolution::NonUniform{512});
		r.conv->prepare({sr, (juce::uint32)samplesPerBlock, 2});
		r.buf.setSize(2, samplesPerBlock);
		r.key = -1;
	}
	roomBefore.fill(-1);
	roomLeaving.fill(-1);
	roomFadeLeft.fill(0);
	volume.reset(sr, 0.05);
	for (int g = 0; g < MAX_GUITARS; ++g)
	{
		stripGain[(size_t)g].reset(sr, 0.05);
		stripPan[(size_t)g].reset(sr, 0.05);
	}
	sampleRate.store(sr);
	solver.notify();
}

bool GRMGuitarProcessor::isBusesLayoutSupported(const BusesLayout &layouts) const
{
	const auto main = layouts.getMainOutputChannelSet();
	if (main != juce::AudioChannelSet::mono() && main != juce::AudioChannelSet::stereo())
		return false;
	for (int b = 1; b < layouts.outputBuses.size(); ++b)
	{
		const auto &set = layouts.outputBuses.getReference(b);
		if (!set.isDisabled() && set != juce::AudioChannelSet::stereo())
			return false;
	}
	return true;
}

void GRMGuitarProcessor::processBlock(juce::AudioBuffer<float> &buffer, juce::MidiBuffer &midi)
{
	juce::ScopedNoDenormals noDenormals;
	const int n = buffer.getNumSamples();
	const double sr = getSampleRate();
	const int count = guitarCount.load();
	const bool patternMode = params.getRawParameterValue("midi_mode")->load() > 0.5f;
	const bool playingOwn = internalPlaying.load();

	// ---------------------------------------------------------------- where the song is (one clock for every guitar)
	SongClock clock;
	clock.loop = params.getRawParameterValue("loop")->load() > 0.5f;
	double tempo = params.getRawParameterValue("tempo")->load();
	if (params.getRawParameterValue("follow_host")->load() > 0.5f)
		if (auto *ph = getPlayHead())
			if (auto pos = ph->getPosition())
			{
				if (auto bpm = pos->getBpm())
					tempo = *bpm;
				if (pos->getIsPlaying())
					if (auto ppq = pos->getPpqPosition())
					{
						clock.host = true;
						clock.playing = true;
						clock.beat = *ppq;
					}
			}
	if (patternMode && !playingOwn)
		clock.host = clock.playing = false; // the keys play the patterns, not the timeline
	hostPlaying.store(clock.host);
	tempo = juce::jlimit(20.0, 400.0, tempo);
	if (std::abs(tempo - currentTempo.load()) > 0.01)
		currentTempo.store(tempo);
	clock.beats_per_sample = tempo / 60.0 / sr;
	if (!clock.host)
	{
		const double seek = internalSeek.exchange(-1.0);
		if (seek >= 0)
		{
			internalStart = seek;
			internalElapsed = 0.0;
		}
		clock.playing = playingOwn;
		clock.start = internalStart;
		clock.beat = internalElapsed;
	}

	// ---------------------------------------------------------------- every guitar: newest networks, MIDI, strings
	for (int g = 0; g < count; ++g)
	{
		tracks[(size_t)g]->ensure(n);
		tracks[(size_t)g]->begin(patternMode, playingOwn);
	}
	// the host stopped: what MIDI keys were holding stops too (some hosts send no note-off on stop)
	bool hostNow = false;
	if (auto *ph = getPlayHead())
		if (auto pos = ph->getPosition())
			hostNow = pos->getIsPlaying();

	if (hostWasPlaying && !hostNow)
	{
		for (int g = 0; g < count; ++g)
		{
			tracks[(size_t)g]->releaseKeys();
			tracks[(size_t)g]->engine.all_off();
		}
	}
	else if (!hostWasPlaying && hostNow)
	{
		for (int g = 0; g < count; ++g)
		{
			tracks[(size_t)g]->releaseKeys();
			tracks[(size_t)g]->engine.all_off();
			tracks[(size_t)g]->engine.reset_strings();
		}
	}
	hostWasPlaying = hostNow;

	// Note-ons follow the configured route. Releases follow the notes that are still held.
	const bool byChannel = params.getRawParameterValue("midi_route")->load() > 0.5f;
	const int sel = juce::jlimit(0, count - 1, selected.load());
	for (const auto meta : midi)
	{
		const auto msg = meta.getMessage();
		const int at = juce::jlimit(0, n, meta.samplePosition);
		const int channel = msg.getChannel();
		auto dispatch = [&](int g)
		{
			auto &track = *tracks[(size_t)g];
			track.renderTo(at, clock);
			track.midi(msg);
		};

		if (msg.isNoteOff() || msg.isAllNotesOff() || msg.isAllSoundOff())
		{
			const int pitch = msg.isNoteOff() ? msg.getNoteNumber() : -1;
			for (int g = 0; g < count; ++g)
				if (tracks[(size_t)g]->holdsMidiNote(channel, pitch))
					dispatch(g);
		}
		else if (msg.isPitchWheel() || msg.isChannelPressure() || msg.isAftertouch() ||
				 (msg.isController() && msg.getControllerNumber() == 74))
		{
			// MPE expression: every guitar keeps each channel's state, the ones holding its notes answer
			for (int g = 0; g < count; ++g)
				dispatch(g);
		}
		else if (msg.isNoteOn())
		{
			if (patternMode && !playingOwn && !byChannel)
			{
				// A pattern key launches the scene on every guitar equipped with that pattern.
				for (int g = 0; g < count; ++g)
					dispatch(g);
			}
			else
			{
				const int target = byChannel && channel >= 1 && channel <= count ? channel - 1 : sel;
				dispatch(target);
			}
		}
	}

	// The room routing and the mixer use the same per-block control values.
	std::array<GuitarTrack::MixerValues, MAX_GUITARS> mix{};
	bool solo = false;
	for (int g = 0; g < count; ++g)
	{
		auto &values = mix[(size_t)g];
		values = tracks[(size_t)g]->mixerValues();
		solo |= values.solo;
	}

	// the rooms: guitars in the same room, going to the same output, share one (it costs as much as the strings)
	for (auto &r : rooms)
	{
		r.used = false;
		if (r.buf.getNumSamples() < n)
			r.buf.setSize(2, n, false, false, true);
		r.buf.clear();
	}
	const int tailBlocks = (int)(4.0 * sr / juce::jmax(1, n)); // a room rings on after its guitars stop
	for (int g = 0; g < count; ++g)
	{
		auto &t = *tracks[(size_t)g];
		roomOf[(size_t)g] = -1;
		const long key = t.roomKey();
		if (key < 0)
			continue;
		const int bus = mix[(size_t)g].ownOutput ? g + 1 : 0;
		int slot = -1;
		for (int k = 0; k < MAX_GUITARS && slot < 0; ++k)
			if (rooms[(size_t)k].key == key && rooms[(size_t)k].bus == bus)
				slot = k;
		if (slot < 0) // a free room (or one whose tail has died out)
			for (int k = 0; k < MAX_GUITARS && slot < 0; ++k)
				if (rooms[(size_t)k].conv && (rooms[(size_t)k].key < 0 || rooms[(size_t)k].idle > tailBlocks))
					if (auto *share = t.roomShare())
					{
						rooms[(size_t)k].conv->loadImpulseResponse(std::move(*share), sr, juce::dsp::Convolution::Stereo::yes,
																   juce::dsp::Convolution::Trim::no,
																   juce::dsp::Convolution::Normalise::no);
						share->setSize(0, 0);
						rooms[(size_t)k].conv->reset();
						rooms[(size_t)k].key = key;
						rooms[(size_t)k].bus = bus;
						rooms[(size_t)k].idle = 0;
						slot = k;
					}
		roomOf[(size_t)g] = slot >= 0 ? slot : -2; // no room to share yet: its own
		if (slot >= 0)
			rooms[(size_t)slot].used = true;
	}
	const int roomFade = juce::jmax(1, (int)(grmg::ROOM_SWITCH_S * sr));
	for (int g = 0; g < count; ++g)
		if (roomOf[(size_t)g] != roomBefore[(size_t)g])
		{
			roomLeaving[(size_t)g] = roomBefore[(size_t)g];
			roomFadeLeft[(size_t)g] = roomFade;
			roomBefore[(size_t)g] = roomOf[(size_t)g];
		}

	for (int g = 0; g < count; ++g)
	{
		tracks[(size_t)g]->renderTo(n, clock);
		tracks[(size_t)g]->finish(n, roomOf[(size_t)g] == -2);
	}
	songBeat.store(clock.playing ? (clock.host ? clock.beat : clock.start + clock.beat) : -1.0);
	if (!clock.host && clock.playing)
	{
		internalElapsed += n * clock.beats_per_sample;
		if (!clock.loop)
		{ // the end of the longest guitar, and 4 s of ringing
			double longest = 0.0;
			for (int g = 0; g < count; ++g)
				if (const auto *p = tracks[(size_t)g]->engine.performance())
					longest = std::max(longest, p->length_beats);
			if (internalStart + internalElapsed > longest + 4.0 * tempo / 60.0)
				internalPlaying.store(false);
		}
	}

	// ---------------------------------------------------------------- the mixer: each guitar to its output
	for (int ch = 0; ch < buffer.getNumChannels(); ++ch)
		buffer.clear(ch, 0, n);
	// an output the host enabled and gave channels for (a host may pass fewer channels than the layout says)
	auto usable = [&](int b)
	{
		auto *bus = getBus(false, b);
		return bus && bus->isEnabled() && bus->getNumberOfChannels() > 0 && getChannelIndexInProcessBlockBuffer(false, b, bus->getNumberOfChannels() - 1) < buffer.getNumChannels();
	};
	auto mainBus = getBusBuffer(buffer, false, 0);
	for (int g = 0; g < count; ++g)
	{
		auto &t = *tracks[(size_t)g];
		const auto &values = mix[(size_t)g];
		const bool silent = values.mute || (solo && !values.solo);
		stripGain[(size_t)g].setTargetValue(silent ? 0.0f : dbToGain(values.gainDb) * values.level);
		stripPan[(size_t)g].setTargetValue(values.pan);
		const bool own = values.ownOutput && usable(g + 1);
		const int room = roomOf[(size_t)g];
		auto bus = own ? getBusBuffer(buffer, false, g + 1) : mainBus;
		// the direct sound to the output, what it sends to its shared room (if it is in one) to that room, and while
		// it changes rooms, to the one it leaves (fading out)
		auto roomSide = [&](int slot, int ch)
		{ return slot >= 0 && rooms[(size_t)slot].key >= 0 ? rooms[(size_t)slot].buf.getWritePointer(ch) : nullptr; };
		float *roomL = roomSide(room, 0), *roomR = roomSide(room, 1);
		const int leaving = roomFadeLeft[(size_t)g] > 0 ? roomLeaving[(size_t)g] : -1;
		float *leftL = roomSide(leaving, 0), *leftR = roomSide(leaving, 1);
		int &fadeLeft = roomFadeLeft[(size_t)g];
		const float *l = t.out.getReadPointer(0), *r = t.out.getReadPointer(1);
		const float *sendL = t.send.getReadPointer(0), *sendR = t.send.getReadPointer(1);
		float peakL = 0.0f, peakR = 0.0f;
		for (int k = 0; k < n; ++k)
		{
			const float gain = stripGain[(size_t)g].getNextValue(), pan = stripPan[(size_t)g].getNextValue();
			// a balance: the centre keeps both sides at full level (the one-guitar versions' level)
			const float gl = gain * std::min(1.0f, 1.0f - pan), gr = gain * std::min(1.0f, 1.0f + pan);
			peakL = std::max(peakL, std::abs(gl * l[k]));
			peakR = std::max(peakR, std::abs(gr * r[k]));
			if (bus.getNumChannels() == 1)
			{
				bus.addSample(0, k, 0.5f * (gl * l[k] + gr * r[k]));
			}
			else if (bus.getNumChannels() >= 2)
			{
				bus.addSample(0, k, gl * l[k]);
				bus.addSample(1, k, gr * r[k]);
			}
			const float leave = fadeLeft > 0 ? (float)fadeLeft / (float)roomFade : 0.0f;
			fadeLeft = juce::jmax(0, fadeLeft - 1);
			if (roomL != nullptr)
			{
				roomL[k] += (1.0f - leave) * gl * sendL[k];
				roomR[k] += (1.0f - leave) * gr * sendR[k];
			}
			if (leftL != nullptr)
			{
				leftL[k] += leave * gl * sendL[k];
				leftR[k] += leave * gr * sendR[k];
			}
		}
		// the meters: the highest since the mixer last read them
		raisePeak(stripPeaks[(size_t)g][0], peakL);
		raisePeak(stripPeaks[(size_t)g][1], peakR);
	}
	// the shared rooms, each into its output
	for (auto &r : rooms)
	{
		if (r.key < 0 || !r.conv)
			continue;
		r.idle = r.used ? 0 : r.idle + 1;
		if (r.idle > tailBlocks)
			continue;
		juce::dsp::AudioBlock<float> block(r.buf.getArrayOfWritePointers(), 2, (size_t)n);
		r.conv->process(juce::dsp::ProcessContextReplacing<float>(block));
		auto out = r.bus > 0 && usable(r.bus) ? getBusBuffer(buffer, false, r.bus) : mainBus;
		for (int ch = 0; ch < out.getNumChannels(); ++ch)
			out.addFrom(ch, 0, r.buf, juce::jmin(ch, 1), 0, n, out.getNumChannels() == 1 ? 0.5f : 1.0f);
		if (out.getNumChannels() == 1)
			out.addFrom(0, 0, r.buf, 1, 0, n, 0.5f);
	}
	// the main output's volume, then a peak limiter on every output that only acts above LIMIT and lowers the gain
	// smoothly instead of bending the wave
	volume.setTargetValue(volumeParam->load());
	for (int k = 0; k < n; ++k)
	{
		const float v = volume.getNextValue();
		for (int ch = 0; ch < mainBus.getNumChannels(); ++ch)
			mainBus.setSample(ch, k, mainBus.getSample(ch, k) * v);
	}
	constexpr float LIMIT = 0.89f;
	const float release = std::exp(-1.0f / (0.15f * (float)sr));
	for (int b = 0; b < getBusCount(false) && b <= MAX_GUITARS; ++b)
	{
		if (b > 0 && !usable(b))
			continue;
		auto bus = getBusBuffer(buffer, false, b);
		float &lg = limiterGain[(size_t)b];
		for (int k = 0; k < n; ++k)
		{
			float peak = 0.0f;
			for (int ch = 0; ch < bus.getNumChannels(); ++ch)
				peak = std::max(peak, std::abs(bus.getSample(ch, k)));
			const float need = peak > LIMIT ? LIMIT / peak : 1.0f;
			lg = need < lg ? need : 1.0f - (1.0f - lg) * release;
			for (int ch = 0; ch < bus.getNumChannels(); ++ch)
				bus.setSample(ch, k, bus.getSample(ch, k) * lg);
		}
	}
	// the master's meter: the main output as it leaves
	for (int ch = 0; ch < 2; ++ch)
		raisePeak(masterPeaks[(size_t)ch], mainBus.getNumChannels() > 0 ? mainBus.getMagnitude(std::min(ch, mainBus.getNumChannels() - 1), 0, n) : 0.0f);
}

std::pair<float, float> GRMGuitarProcessor::takeMasterPeaks()
{
	return {masterPeaks[0].exchange(0.0f), masterPeaks[1].exchange(0.0f)};
}

std::pair<float, float> GRMGuitarProcessor::takeStripPeaks(int g)
{
	if (g < 0 || g >= MAX_GUITARS)
		return {0.0f, 0.0f};
	return {stripPeaks[(size_t)g][0].exchange(0.0f), stripPeaks[(size_t)g][1].exchange(0.0f)};
}

juce::AudioProcessorEditor *GRMGuitarProcessor::createEditor() { return new GRMGuitarEditor(*this); }

// ================================================================== state
// Guitar 1 keeps the keys of the one-guitar versions ("song", "pattern_count", "pattern_0"...), so that an older
// session opens as it was and an older version still reads guitar 1 of a newer session.
void GRMGuitarProcessor::getStateInformation(juce::MemoryBlock &destData)
{
	auto state = params.copyState();
	const int count = guitarCount.load();
	state.setProperty("guitars", count, nullptr);
	state.setProperty("selected", selected.load(), nullptr);
	for (int g = 0; g < count; ++g)
	{
		const auto patterns = tracks[(size_t)g]->getPatterns();
		auto key = [g](const juce::String &k)
		{ return GuitarTrack::paramId(g, k); };
		if (g == 0)
			state.setProperty("song", juce::String(patterns[0].to_text()), nullptr);
		state.setProperty(key("pattern_count"), (int)patterns.size(), nullptr);
		for (size_t k = 0; k < patterns.size(); ++k)
			state.setProperty(key("pattern_" + juce::String((int)k)), juce::String(patterns[k].to_text()), nullptr);
		state.setProperty(key("editing"), tracks[(size_t)g]->getEditingPattern(), nullptr);
		state.setProperty(key("preset"), getPresetName(g), nullptr);
	}
	state.setProperty("seed", (int)seed.load(), nullptr);

	state.setProperty("ui_key", persistentKey.load(), nullptr);
	state.setProperty("ui_scale", persistentScale.load(), nullptr);
	state.setProperty("ui_chord_root", persistentChordRoot.load(), nullptr);
	state.setProperty("ui_chord_quality", persistentChordQuality.load(), nullptr);
	state.setProperty("ui_snap_index", persistentSnapIndex.load(), nullptr);
	state.setProperty("ui_strum_pattern", persistentStrumPattern.load(), nullptr);
	state.setProperty("ui_arp_pattern", persistentArpPattern.load(), nullptr);
	state.setProperty("ui_fill_count", persistentFillCount.load(), nullptr);

	if (auto xml = state.createXml())
		copyXmlToBinary(*xml, destData);
}

void GRMGuitarProcessor::setStateInformation(const void *data, int sizeInBytes)
{
	auto xml = getXmlFromBinary(data, sizeInBytes);
	if (!xml || !xml->hasTagName(params.state.getType()))
		return;
	auto tree = juce::ValueTree::fromXml(*xml);
	const int count = juce::jlimit(1, MAX_GUITARS, (int)tree.getProperty("guitars", 1));
	for (int g = 0; g < count; ++g)
	{
		auto key = [g](const juce::String &k)
		{ return GuitarTrack::paramId(g, k); };
		std::vector<grmg::Song> loaded;
		const int n = tree.getProperty(key("pattern_count"), 0);
		for (int k = 0; k < juce::jmin(n, MAX_PATTERNS); ++k)
		{
			grmg::Song s;
			if (s.from_text(tree.getProperty(key("pattern_" + juce::String(k))).toString().toStdString()))
				loaded.push_back(s);
		}
		if (loaded.empty() && g == 0 && tree.hasProperty("song"))
		{ // a session of the first versions: one pattern
			grmg::Song s;
			if (s.from_text(tree.getProperty("song").toString().toStdString()))
				loaded.push_back(s);
		}
		if (loaded.empty())
		{
			grmg::Song empty;
			empty.bars = 4;
			loaded.push_back(empty);
		}
		tracks[(size_t)g]->setPatterns(loaded, (int)tree.getProperty(key("editing"), 0));
		tree.removeProperty(key("pattern_count"), nullptr);
		tree.removeProperty(key("editing"), nullptr);
		setPresetName(g, tree.getProperty(key("preset")).toString());
		tree.removeProperty(key("preset"), nullptr);
		for (int k = 0; k < n; ++k)
			tree.removeProperty(key("pattern_" + juce::String(k)), nullptr);
	}
	guitarCount.store(count);
	selected.store(juce::jlimit(0, count - 1, (int)tree.getProperty("selected", 0)));
	if (tree.hasProperty("seed"))
		seed.store((unsigned)(juce::int64)tree.getProperty("seed"));

	if (tree.hasProperty("ui_key"))
		persistentKey.store((int)tree.getProperty("ui_key", 0));
	if (tree.hasProperty("ui_scale"))
		persistentScale.store((int)tree.getProperty("ui_scale", 0));
	if (tree.hasProperty("ui_chord_root"))
		persistentChordRoot.store((int)tree.getProperty("ui_chord_root", 0));
	if (tree.hasProperty("ui_chord_quality"))
		persistentChordQuality.store((int)tree.getProperty("ui_chord_quality", 0));
	if (tree.hasProperty("ui_snap_index"))
		persistentSnapIndex.store((int)tree.getProperty("ui_snap_index", 4));
	if (tree.hasProperty("ui_strum_pattern"))
		persistentStrumPattern.store((int)tree.getProperty("ui_strum_pattern", 2));
	if (tree.hasProperty("ui_arp_pattern"))
		persistentArpPattern.store((int)tree.getProperty("ui_arp_pattern", 2));
	if (tree.hasProperty("ui_fill_count"))
		persistentFillCount.store((int)tree.getProperty("ui_fill_count", 1));

	for (auto id : {"song", "guitars", "selected", "seed",
					"ui_key", "ui_scale", "ui_chord_root", "ui_chord_quality",
					"ui_snap_index", "ui_strum_pattern", "ui_arp_pattern", "ui_fill_count"})
		tree.removeProperty(id, nullptr);

	params.replaceState(tree);
	guitarVersion.fetch_add(1);
	stateVersion.fetch_add(1);
	solver.notify();
}

juce::AudioProcessor *JUCE_CALLTYPE createPluginFilter() { return new GRMGuitarProcessor(); }
