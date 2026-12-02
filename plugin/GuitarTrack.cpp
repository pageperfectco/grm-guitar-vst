// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Anthony Charretier
#include "GuitarTrack.h"

using namespace grmg;

namespace
{
	// the parameters of one guitar's open strings' notes (Custom tuning), low string to high
	std::array<juce::String, NUM_STRINGS> openNoteIds(int guitar)
	{
		std::array<juce::String, NUM_STRINGS> ids;
		for (int k = 0; k < NUM_STRINGS; ++k)
			ids[(size_t)k] = GuitarTrack::paramId(guitar, OPEN_NOTE_PARAMS[k]);
		return ids;
	}
}

GuitarTrack::GuitarTrack(juce::AudioProcessorValueTreeState &s, int i)
	: index(i), state(s), tuning(s, paramId(i, "tuning"), openNoteIds(i)),
	  mixParams{s.getRawParameterValue(paramId("mix_gain")), s.getRawParameterValue(paramId("mix_level")),
				s.getRawParameterValue(paramId("mix_pan")), s.getRawParameterValue(paramId("mix_mute")),
				s.getRawParameterValue(paramId("mix_solo")), s.getRawParameterValue(paramId("mix_out"))},
	  bodyAmount(s.getRawParameterValue(paramId("body_amount"))),
	  roomOn(s.getRawParameterValue(paramId("room_on"))),
	  roomDistance(s.getRawParameterValue(paramId("room_distance")))
{
	for (size_t k = 0; k < voiceParams.size(); ++k)
		voiceParams[k] = s.getRawParameterValue(paramId(VOICE_TUNABLES[k].id));
	if (i > 0)
	{
		grmg::Song empty;
		empty.bars = 4;
		patterns = {empty};
	}
}

GuitarTrack::MixerValues GuitarTrack::mixerValues() const
{
	return {mixParams.gainDb->load(), mixParams.level->load(), mixParams.pan->load(),
			mixParams.mute->load() > 0.5f, mixParams.solo->load() > 0.5f, mixParams.ownOutput->load() > 0.5f};
}

models::Settings GuitarTrack::readSettings() const
{
	auto v = [&](const char *id)
	{ return (double)param(id); };
	auto b = [&](const char *id)
	{ return param(id) > 0.5f; };
	auto c = [&](const char *id)
	{ return (int)std::lround(param(id)); };
	models::Settings s;
	s.open_midi = openNotes();
	s.string_set = c("string_set");
	s.scale_mm = std::round(v("scale_mm"));
	s.string_age = v("string_age");
	s.brightness = v("brightness");
	s.core = v("core");
	s.stiff = b("stiff");
	s.pick = c("attack") == 0;
	s.pluck = v("pluck");
	s.force = v("force");
	s.pick_mm = v("pick");
	s.palm_mm = std::round(v("palm_mm"));
	// steps of 0.05 in log (each one a palm network to solve); below grmg::PALM_OFF the palm is lifted
	s.palm_intensity = v("palm_intensity") < grmg::PALM_OFF
						   ? 0.0
						   : std::pow(10.0, std::round(std::log10(v("palm_intensity")) / 0.05) * 0.05);
	s.body_size = v("body_size");
	s.top_mm = v("top_mm");
	s.coupling = v("coupling");
	s.braces_g = v("braces_g");
	s.body_q = v("body_q");
	s.wood = juce::jlimit(0, grmg::NUM_WOODS - 1, c("wood"));
	s.density_pct = std::round(v("density_pct"));
	s.hollow = std::round(v("hollow") * 50.0) / 50.0; // steps of 0.02 (each a body network to solve)
	s.sensor = juce::jlimit(0, 3, c("sensor"));
	s.pickup_mm = std::round(v("pickup_mm"));
	s.pickup_height_mm = std::round(v("pickup_height_mm") * 10.0) / 10.0;
	s.pickup_type = juce::jlimit(0, grmg::NUM_PICKUP_TYPES - 1, c("pickup_type"));
	s.cable_pf = std::round(v("cable_pf") / 10.0) * 10.0;
	s.pickup_bridge_on = b("pickup_bridge_on");
	s.pickup_middle_on = b("pickup_middle_on");
	s.pickup_neck_on = b("pickup_neck_on");
	s.pickup_bridge_split = b("pickup_bridge_split");
	s.pickup_bridge_type = juce::jlimit(0, grmg::NUM_PICKUP_TYPES - 1, c("pickup_bridge_type"));
	s.pickup_middle_type = juce::jlimit(0, grmg::NUM_PICKUP_TYPES - 1, c("pickup_middle_type"));
	s.pickup_neck_type = juce::jlimit(0, grmg::NUM_PICKUP_TYPES - 1, c("pickup_neck_type"));

	// the amplifier: each channel's voicing and knobs, the pedal, the cabinet, the rig's own knobs
	s.amp.on = b("amp_on");
	for (const auto &channel : grmg::AMP_CHANNELS)
	{
		auto &knobs = s.amp.*channel.channel;
		knobs.voicing = juce::jlimit(0, (int)grmg::AMP_VOICINGS.size() - 1, c(channel.voicing));
		for (const auto &t : grmg::AMP_CHANNEL_TUNABLES)
			knobs.*t.field = v(grmg::amp_channel_id(channel, t.id).c_str());
	}
	s.amp.drive.on = b("amp_od_on");
	for (const auto &t : grmg::OVERDRIVE_TUNABLES)
		s.amp.drive.*t.field = v(t.id);
	s.amp.cabinet.kind = juce::jlimit(0, (int)std::size(grmg::CABINETS) - 1, c("amp_cab"));
	for (const auto &t : grmg::CABINET_TUNABLES)
		s.amp.cabinet.*t.field = v(t.id);
	for (const auto &t : grmg::AMP_TUNABLES)
		s.amp.*t.field = v(t.id);
	// --------------------------------------

	s.feedback_amount = param("feedback_amount");
	s.feedback_distance = param("feedback_distance");
	s.feedback_target = (int)std::lround(param("feedback_target"));

	s.body_amount = bodyAmount->load();
	s.sympathy = b("sympathy");
	s.room_on = roomOn->load() > 0.5f;
	s.room_size = juce::jlimit(0, 3, c("room_size"));
	s.room_material = juce::jlimit(0, 5, c("room_material"));
	s.room_distance = v("room_distance"); // heard as it moves (the listener glides), solved for nothing
	s.human = b("human");
	s.human_amount = std::round(v("human_amount") * 20.0) / 20.0;
	s.swing_cm = v("swing_cm");
	s.feel_depth = v("feel_depth");
	s.imperfection = v("imperfection");
	s.palm_coupling = v("palm_coupling");
	s.finger_noises = b("finger_noises");
	s.finger_force = v("finger_force");
	for (const auto &t : HAND_TUNABLES)
		s.*t.field = v(t.id);
	return s;
}

// ================================================================== patterns
grmg::Song GuitarTrack::getSong() const
{
	std::lock_guard<std::mutex> lock(songLock);
	return patterns[(size_t)juce::jlimit(0, (int)patterns.size() - 1, editing.load())];
}

void GuitarTrack::setSong(const grmg::Song &s)
{
	{
		std::lock_guard<std::mutex> lock(songLock);
		patterns[(size_t)juce::jlimit(0, (int)patterns.size() - 1, editing.load())] = s;
	}
	songVersion.fetch_add(1);
}

std::vector<grmg::Song> GuitarTrack::getPatterns() const
{
	std::lock_guard<std::mutex> lock(songLock);
	return patterns;
}

void GuitarTrack::setPatterns(const std::vector<grmg::Song> &p, int k)
{
	if (p.empty())
		return;
	{
		std::lock_guard<std::mutex> lock(songLock);
		patterns = p;
		editing.store(juce::jlimit(0, (int)p.size() - 1, k));
	}
	songVersion.fetch_add(1);
	patternVersion.fetch_add(1);
}

int GuitarTrack::getPatternCount() const
{
	std::lock_guard<std::mutex> lock(songLock);
	return (int)patterns.size();
}

void GuitarTrack::selectPattern(int k)
{
	{
		std::lock_guard<std::mutex> lock(songLock);
		k = juce::jlimit(0, (int)patterns.size() - 1, k);
	}
	if (k == editing.load())
		return;
	editing.store(k);
	patternVersion.fetch_add(1);
}

void GuitarTrack::addPattern(bool duplicate)
{
	grmg::Song fresh;
	{
		std::lock_guard<std::mutex> lock(songLock);
		const int curIdx = juce::jlimit(0, (int)patterns.size() - 1, editing.load());
		const auto &current = patterns[(size_t)curIdx];

		if (duplicate)
		{
			fresh = current;
		}
		else
		{
			fresh.bars = 1;
			fresh.tempo = current.tempo;
			fresh.beats_per_bar = current.beats_per_bar;
		}
		fresh.key = current.key;
		fresh.scale = current.scale;
	}
	insertPattern(fresh);
}

void GuitarTrack::insertPattern(const grmg::Song &s)
{
	int k;
	{
		std::lock_guard<std::mutex> lock(songLock);
		if ((int)patterns.size() >= MAX_PATTERNS)
			return;
		k = editing.load() + 1;
		patterns.insert(patterns.begin() + k, s);
	}
	editing.store(k);
	patternVersion.fetch_add(1);
	songVersion.fetch_add(1);
}

void GuitarTrack::deletePattern()
{
	{
		std::lock_guard<std::mutex> lock(songLock);
		if (patterns.size() <= 1)
			return;
		const int k = editing.load();
		patterns.erase(patterns.begin() + k);
		editing.store(juce::jmin(k, (int)patterns.size() - 1));
	}
	patternVersion.fetch_add(1);
	songVersion.fetch_add(1);
}

// ================================================================== solver thread
GuitarTrack::ModelHolder *GuitarTrack::makeHolder(std::shared_ptr<const grmg::Model> m)
{
	auto *h = new ModelHolder;
	h->model = m;
	if (!m->body_ir.empty())
	{
		h->body.setSize(1, (int)m->body_ir.size());
		std::copy(m->body_ir.begin(), m->body_ir.end(), h->body.getWritePointer(0));
	}
	if (!m->room_ir[0].empty())
	{
		h->room.setSize(2, (int)m->room_ir[0].size());
		for (int ch = 0; ch < 2; ++ch)
			std::copy(m->room_ir[(size_t)ch].begin(), m->room_ir[(size_t)ch].end(), h->room.getWritePointer(ch));
		h->roomShare.makeCopyOf(h->room);
	}
	return h;
}

void GuitarTrack::solveStep(double sr, unsigned seed, double tempo, bool loop, std::atomic<bool> &solving, std::atomic<int> &stage,
							const std::function<bool()> &stop)
{
	using M = grmg::Model;
	auto sameSettings = [](const models::Settings &a, const models::Settings &b)
	{
		return a.amp == b.amp && M::same_strings(a, b) && M::same_attack(a, b) && M::same_palm(a, b) && M::same_body(a, b) &&
			   M::same_room(a, b) && M::same_feedback(a, b);
	};
	auto samePlayer = [](const models::Settings &a, const models::Settings &b)
	{
		const bool tunables = std::all_of(std::begin(HAND_TUNABLES), std::end(HAND_TUNABLES), [&](const auto &t)
										  { return std::abs(a.*t.field - b.*t.field) < 1e-9; });
		return tunables && a.player() == b.player();
	};
	collect();
	const auto s = readSettings();
	// 1) the networks of the sound: strings first (instant), then the palm and the room (slower)
	if (!model || !sameSettings(s, solvedFor) || std::abs(sr - modelRate) > 1e-6)
	{
		solving.store(true);
		try
		{
			auto quick = std::make_shared<grmg::Model>();
			quick->solve(s, sr, model ? model.get() : nullptr, false);
			modelBox.post(makeHolder(quick));
			stage.store(1);
			if (stop())
				return;
			auto full = std::make_shared<grmg::Model>();
			full->solve(s, sr, quick.get(), true);
			model = full;
			solvedFor = s;
			modelRate = sr;
			modelBox.post(makeHolder(full));
			{
				std::lock_guard<std::mutex> lock(shownLock);
				shownModel = full;
			}
			stage.store(2);
		}
		catch (const std::exception &e)
		{
			DBG("GRM solver: " << e.what());
			solvedFor = s; // do not loop on a setting the networks cannot solve
			modelRate = sr;
		}
		solving.store(false);
	}
	else if (std::abs(model->s.string_age - s.string_age) > 1e-12 || std::abs(model->s.brightness - s.brightness) > 1e-12 || !M::same_pickups(model->s, s) || model->s.sympathy != s.sympathy)
	{
		auto copy = std::make_shared<grmg::Model>(*model);
		copy->s.string_age = s.string_age;
		copy->solve_losses();
		copy->s.sensor = s.sensor;
		copy->s.pickup_mm = s.pickup_mm;
		copy->s.pickup_height_mm = s.pickup_height_mm;
		copy->s.pickup_type = s.pickup_type;
		copy->s.cable_pf = s.cable_pf;
		copy->s.pickup_bridge_on = s.pickup_bridge_on;
		copy->s.pickup_middle_on = s.pickup_middle_on;
		copy->s.pickup_neck_on = s.pickup_neck_on;
		copy->s.pickup_bridge_split = s.pickup_bridge_split;
		copy->s.pickup_bridge_type = s.pickup_bridge_type;
		copy->s.pickup_middle_type = s.pickup_middle_type;
		copy->s.pickup_neck_type = s.pickup_neck_type;
		copy->solve_pickup();
		copy->s.brightness = s.brightness;
		copy->s.sympathy = s.sympathy;
		model = copy;
		modelBox.post(makeHolder(copy));
		std::lock_guard<std::mutex> lock(shownLock);
		shownModel = copy;
	}
	// 2) the patterns, played by the player network (only the changed ones when nothing else moved)
	const int version = songVersion.load();
	const bool everything = seed != compiledSeed || std::abs(tempo - compiledTempo) > 0.01 || loop != compiledLoop || model.get() != compiledModel || !samePlayer(s, compiledPlayer);
	if (model && (version != compiledSong || everything))
	{
		const auto songs = getPatterns();
		try
		{
			models::Settings ps = model->s; // the player settings of now, with the model's networks
			ps.player() = s.player();
			for (const auto &t : HAND_TUNABLES)
				ps.*t.field = s.*t.field;
			auto m = std::make_shared<grmg::Model>(*model);
			m->s = ps;
			models::CompileOptions o;
			o.tempo = tempo;
			o.seed = seed + 7919u * (unsigned)index; // each guitarist plays with imprecisions of his own
			o.loop = loop;
			auto *set = new PerformanceSet;
			set->model = m;
			std::vector<std::string> texts;
			for (size_t k = 0; k < songs.size(); ++k)
			{
				texts.push_back(songs[k].to_text());
				if (!everything && k < compiledTexts.size() && compiledTexts[k] == texts.back())
					set->list.push_back(compiledPerfs[k]);
				else
					set->list.push_back(std::shared_ptr<const grmg::Performance>(grmg::compile_song(compiler, songs[k], m, o)));
			}
			compiledTexts = texts;
			compiledPerfs = set->list;
			compiledModelShared = m;
			perfBox.post(set);
		}
		catch (const std::exception &e)
		{
			DBG("GRM compiler: " << e.what());
		}
		compiledSong = version;
		compiledSeed = seed;
		compiledTempo = tempo;
		compiledLoop = loop;
		compiledModel = model.get();
		compiledPlayer = s;
	}
}

// ================================================================== audio thread
void GuitarTrack::prepare(double sr, int block)
{
	engine.prepare(sr);
	bodyConv.prepare({sr, (juce::uint32)block, 1});
	roomConv.prepare({sr, (juce::uint32)block, 2});
	dry.setSize(1, block);
	pickupBuf.setSize(1, block);
	out.setSize(2, block);
	send.setSize(2, block);
	bodyMix.reset(sr, 0.05);
	listener.prepare(sr);
	listening = ownRoomBefore = false;
}

float GuitarTrack::param(const char *k) const
{
	auto *p = state.getRawParameterValue(paramId(k));
	return p != nullptr ? p->load() : 0.0f;
}

void GuitarTrack::begin(bool patternModeNow, bool internalPlaying)
{
	if (auto *h = modelBox.take())
	{
		holder = h;
		engine.set_model(h->model.get());
		// impulse responses built by the solver: loading them is wait-free (juce::dsp::Convolution)
		if (h->model->body_id != loadedBody && h->body.getNumSamples() > 0)
		{
			bodyConv.loadImpulseResponse(std::move(h->body), h->model->sample_rate, juce::dsp::Convolution::Stereo::no,
										 juce::dsp::Convolution::Trim::no, juce::dsp::Convolution::Normalise::no);
			loadedBody = h->model->body_id;
		}
		if (h->model->room_id != loadedRoom && h->room.getNumSamples() > 0)
		{
			roomConv.loadImpulseResponse(std::move(h->room), h->model->sample_rate, juce::dsp::Convolution::Stereo::yes,
										 juce::dsp::Convolution::Trim::no, juce::dsp::Convolution::Normalise::no);
			loadedRoom = h->model->room_id;
			roomLoaded = true;
		}
	}
	if (auto *set = perfBox.take())
	{
		// the old set lives until the solver frees it: the engine moves to the same pattern in the new one now,
		// even while no key holds a pattern (it would otherwise keep a performance about to be freed)
		perfSet = set;
		playPattern(enginePattern, false);
	}
	patternMode = patternModeNow;
	keys = patternMode && !internalPlaying;
	if (!keys)
	{
		const int k = editing.load();
		playPattern(k, k != shownPattern); // another pattern: carry the endings
		shownPattern = k;
		heldKey = heldPattern = -1;
	}
	else if (heldPattern >= 0)
	{
		playPattern(heldPattern, false);
	}
	engine.live_palm = param("live_palm") > 0.5f;
	for (size_t k = 0; k < voiceParams.size(); ++k)
		engine.voicing.*VOICE_TUNABLES[k].field = voiceParams[k]->load();
	engine.midi_strings = state.getRawParameterValue("midi_strings")->load() > 0.5f ? grmg::Engine::MidiStrings::channel_per_string
																					: grmg::Engine::MidiStrings::automatic;
	// MPE
	{
		static constexpr double ranges[] = {2.0, 12.0, 24.0, 48.0};
		engine.mpe.on = state.getRawParameterValue("mpe_on")->load() > 0.5f;
		engine.mpe.bend_range = ranges[juce::jlimit(0, 3, (int)std::lround(state.getRawParameterValue("mpe_bend_range")->load()))];
		engine.mpe.press = state.getRawParameterValue("mpe_press")->load();
		engine.mpe.slide_db = state.getRawParameterValue("mpe_slide_db")->load();
		engine.mpe.vel_floor = state.getRawParameterValue("mpe_vel_floor")->load();
	}
	// strings struck on the neck
	const auto scope = uiFifo.read(uiFifo.getNumReady());
	auto play = [&](int start, int size)
	{
		for (int k = 0; k < size; ++k)
		{
			const auto &u = uiPlucks[(size_t)(start + k)];
			engine.pluck_string(u.string, u.fret, u.velocity);
		}
	};
	play(scope.startIndex1, scope.blockSize1);
	play(scope.startIndex2, scope.blockSize2);
	pos = 0;
}

void GuitarTrack::pluckFromInterface(int string, int fret, float velocity)
{
	const auto scope = uiFifo.write(1);
	if (scope.blockSize1 > 0)
		uiPlucks[(size_t)scope.startIndex1] = {string, fret, velocity};
	else if (scope.blockSize2 > 0)
		uiPlucks[(size_t)scope.startIndex2] = {string, fret, velocity};
}

bool GuitarTrack::holdsMidiNote(int channel, int pitch) const
{
	if (keys && heldKey >= 0 && heldChannel == channel && (pitch < 0 || heldKey == pitch))
		return true;
	return engine.holds_midi_note(channel, pitch);
}

void GuitarTrack::midi(const juce::MidiMessage &msg)
{
	const int channel = msg.getChannel();
	if (msg.isNoteOff())
	{
		const int pitch = msg.getNoteNumber();
		if (heldChannel == channel && heldKey == pitch)
			heldKey = heldPattern = -1;
		engine.note_off(pitch, channel);
		return;
	}
	if (msg.isAllNotesOff() || msg.isAllSoundOff())
	{
		if (heldChannel == channel)
			releaseKeys();
		engine.note_off_channel(channel);
		return;
	}
	// MPE expression
	if (msg.isPitchWheel())
	{
		engine.mpe_bend(channel, (msg.getPitchWheelValue() - 8192) / 8192.0);
		return;
	}
	if (msg.isChannelPressure())
	{
		engine.mpe_pressure(channel, -1, msg.getChannelPressureValue() / 127.0);
		return;
	}
	if (msg.isAftertouch())
	{
		engine.mpe_pressure(channel, msg.getNoteNumber(), msg.getAfterTouchValue() / 127.0);
		return;
	}
	if (msg.isController())
	{
		if (msg.getControllerNumber() == 74)
			engine.mpe_slide(msg.getControllerValue() / 127.0);
		return;
	}
	if (keys)
	{
		// a key plays its pattern (its loop) from its start; another key takes over; releasing the key that holds
		// the pattern stops it (the hands stop the strings)
		if (msg.isNoteOn())
		{
			const int k = msg.getNoteNumber() - PATTERN_KEY;
			if (perfSet && perfSet->at(k))
			{
				heldKey = msg.getNoteNumber();
				heldChannel = channel;
				heldPattern = k;
				patternBeat = 0.0;
				playPattern(k, true); // the old pattern's notes end as they were asked
			}
		}
		return;
	}
	if (msg.isNoteOn())
		engine.note_on(msg.getNoteNumber(), engine.mpe_velocity(msg.getFloatVelocity()), channel);
}

void GuitarTrack::playPattern(int k, bool carry)
{
	engine.set_performance(perfSet ? perfSet->at(k) : nullptr, carry);
	enginePattern = k;
}

void GuitarTrack::releaseKeys()
{
	if (heldPattern >= 0 || heldKey >= 0)
		engine.all_off();
	heldKey = heldPattern = -1;
}

void GuitarTrack::renderTo(int at, const SongClock &clock)
{
	if (at <= pos)
		return;
	const int sensor = engine.model() ? engine.model()->s.sensor : 0;
	float *heard = (sensor == 1 || sensor == 3) ? pickupBuf.getWritePointer(0) : nullptr;
	models::Transport tr;
	tr.beats_per_sample = clock.beats_per_sample;
	if (keys)
	{
		tr.loop = true; // a pattern loops while its key is held
		tr.playing = heldPattern >= 0;
		tr.beat = patternBeat;
		if (tr.playing)
			patternBeat += (at - pos) * clock.beats_per_sample;
	}
	else
	{
		tr.loop = clock.loop;
		tr.playing = clock.playing;
		const auto *perf = engine.performance();
		const double origin = perf ? perf->origin : 0.0, len = perf ? perf->length_beats : 16.0;
		if (clock.host)
		{
			const double b = clock.beat + pos * clock.beats_per_sample - origin;
			tr.beat = tr.loop && len > 0 ? positive_mod(b, len) : std::max(0.0, b);
		}
		else
		{
			// the plugin's own clock: Play (or a click) before the loop starts at the loop
			const double start = clock.start < origin ? 0.0 : clock.start - origin;
			const double b = start + clock.beat + pos * clock.beats_per_sample;
			tr.beat = tr.loop && len > 0 ? positive_mod(b, len) : b;
		}
	}
	engine.render(dry.getWritePointer(0) + pos, at - pos, tr, heard ? heard + pos : nullptr);
	playing.store(keys ? heldPattern : (clock.playing ? editing.load() : -1));
	pos = at;
}

long GuitarTrack::roomKey() const
{
	const auto *m = engine.model();
	if (!m || roomOn->load() <= 0.5f || m->room.size < 0 || m->room_ir[0].empty())
		return -1;
	return 1 + m->room.size + (long)std::size(grmg::ROOMS) * (m->room.material + (long)std::size(grmg::MATERIALS) * std::lround(m->sample_rate));
}

juce::AudioBuffer<float> *GuitarTrack::roomShare()
{
	return holder && holder->roomShare.getNumSamples() > 0 ? &holder->roomShare : nullptr;
}

void GuitarTrack::finish(int n, bool ownRoom)
{
	// a value that is not a number would silence the convolutions for good: start the strings again instead
	{
		const float *d0 = dry.getReadPointer(0), *p0 = pickupBuf.getReadPointer(0);
		bool bad = false;
		for (int t = 0; t < n; ++t)
			bad |= !std::isfinite(d0[t]) || !std::isfinite(p0[t]);
		if (bad)
		{
			dry.clear();
			pickupBuf.clear();
			engine.all_off();
			engine.reset_strings();
			bodyConv.reset();
			roomConv.reset();
			listener.reset();
		}
	}
	const auto *model = engine.model();
	const int sensor = model ? model->s.sensor : 0;
	const float *d = dry.getReadPointer(0);
	float *guitar = out.getWritePointer(0); // the guitar, mono, at the output scale
	if (sensor == 1 || sensor == 3) // the engine's pickup output is the jack's: pickups, cable, amplifier
	{
		const float *heard = pickupBuf.getReadPointer(0);
		for (int t = 0; t < n; ++t)
			guitar[t] = OUTPUT_SCALE * (float)(grmg::PICKUP_LEVEL * heard[t]);
	}
	else if (sensor == 2)
	{
		for (int t = 0; t < n; ++t)
			guitar[t] = OUTPUT_SCALE * (float)(grmg::PIEZO_LEVEL * d[t]);
	}
	else
	{
		bodyMix.setTargetValue(bodyAmount->load());
		out.copyFrom(0, 0, dry, 0, 0, n);
		juce::dsp::AudioBlock<float> block(out.getArrayOfWritePointers(), 1, (size_t)n);
		bodyConv.process(juce::dsp::ProcessContextReplacing<float>(block));
		for (int t = 0; t < n; ++t)
		{
			const float a = bodyMix.getNextValue();
			guitar[t] = OUTPUT_SCALE * ((1.0f - a) * d[t] + a * guitar[t]);
		}
	}

	// no room: the guitar as it is, on both sides
	if (roomKey() < 0)
	{
		out.copyFrom(1, 0, out, 0, 0, n);
		send.clear(); // nothing for a room it may be leaving
		listening = ownRoomBefore = false;
		return;
	}
	// the listener in the room: the direct sound after its way to the ears, and the same sound sent to the room (an
	// amplifier sends its share of it: amp_room_mix). Moving the listener glides; the room's response stays.
	const double wet = sensor == 1 || sensor == 3 ? model->s.amp.room_mix : 1.0;
	listener.place(grmg::listener_taps(grmg::ROOMS[model->room.size], roomDistance->load(), wet), listening);
	listening = true;
	listener.process(guitar, out.getArrayOfWritePointers(), send.getArrayOfWritePointers(), n);
	if (ownRoom && roomLoaded)
	{
		if (!ownRoomBefore)
			roomConv.reset(); // what it held is from the last time it was used
		juce::dsp::AudioBlock<float> block(send.getArrayOfWritePointers(), 2, (size_t)n);
		roomConv.process(juce::dsp::ProcessContextReplacing<float>(block));
		out.addFrom(0, 0, send, 0, 0, n);
		out.addFrom(1, 0, send, 1, 0, n);
	}
	ownRoomBefore = ownRoom && roomLoaded;
}

grmg::Song GuitarTrack::getPattern(int k) const
{
	std::lock_guard<std::mutex> lock(songLock);
	if (k >= 0 && k < (int)patterns.size())
		return patterns[(size_t)k];
	return {};
}