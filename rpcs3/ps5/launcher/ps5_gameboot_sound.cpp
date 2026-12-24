// RPCS3-PS5 (PS5SX3 TB23, AI-assisted): the PS3's game-start sound, decoded and cut (see ps5_gameboot_sound.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5_gameboot_sound.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wold-style-cast"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
#endif
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
}
#ifdef __clang__
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace ps5::gameboot_sound
{
	namespace
	{
		// One sample of channel `c` of a decoded frame, as a float (the AC3 decoder gives planar float; the others for safety).
		float sample(const AVFrame* f, int c, int i, int channels)
		{
			switch (f->format)
			{
			case AV_SAMPLE_FMT_FLTP: return reinterpret_cast<const float*>(f->extended_data[c])[i];
			case AV_SAMPLE_FMT_FLT: return reinterpret_cast<const float*>(f->extended_data[0])[i * channels + c];
			case AV_SAMPLE_FMT_S16P: return reinterpret_cast<const int16_t*>(f->extended_data[c])[i] / 32768.0f;
			case AV_SAMPLE_FMT_S16: return reinterpret_cast<const int16_t*>(f->extended_data[0])[i * channels + c] / 32768.0f;
			case AV_SAMPLE_FMT_S32P: return static_cast<float>(reinterpret_cast<const int32_t*>(f->extended_data[c])[i] / 2147483648.0);
			case AV_SAMPLE_FMT_S32: return static_cast<float>(reinterpret_cast<const int32_t*>(f->extended_data[0])[i * channels + c] / 2147483648.0);
			default: return 0.0f;
			}
		}

		// A frame's samples, mixed to stereo, at its own rate, appended to `out`. False for a sample format it cannot read.
		bool append_stereo(const AVFrame* f, std::vector<float>& out)
		{
			const int channels = f->ch_layout.nb_channels;
			const int n = f->nb_samples;

			if (channels <= 0 || n <= 0)
			{
				return true;
			}

			switch (f->format)
			{
			case AV_SAMPLE_FMT_FLTP: case AV_SAMPLE_FMT_FLT: case AV_SAMPLE_FMT_S16P: case AV_SAMPLE_FMT_S16: case AV_SAMPLE_FMT_S32P:
			case AV_SAMPLE_FMT_S32: break;
			default: return false;
			}

			out.reserve(out.size() + static_cast<size_t>(n) * 2);

			if (channels <= 2)
			{
				for (int i = 0; i < n; i++)
				{
					const float l = sample(f, 0, i, channels);
					out.push_back(l);
					out.push_back(channels == 2 ? sample(f, 1, i, channels) : l);
				}

				return true;
			}

			// The decoder did not mix down (it was asked to): ITU-R BS.775's, the front pair whole, the centre and the surrounds at -3 dB, the
			// LFE left out.
			const auto index = [&](AVChannel ch) { return av_channel_layout_index_from_channel(&f->ch_layout, ch); };
			const int fl = index(AV_CHAN_FRONT_LEFT), fr = index(AV_CHAN_FRONT_RIGHT), fc = index(AV_CHAN_FRONT_CENTER);
			const int sl = index(AV_CHAN_SIDE_LEFT) >= 0 ? index(AV_CHAN_SIDE_LEFT) : index(AV_CHAN_BACK_LEFT);
			const int sr = index(AV_CHAN_SIDE_RIGHT) >= 0 ? index(AV_CHAN_SIDE_RIGHT) : index(AV_CHAN_BACK_RIGHT);
			constexpr float k_side = 0.70710678f;

			for (int i = 0; i < n; i++)
			{
				const float c = fc >= 0 ? sample(f, fc, i, channels) * k_side : 0.0f;
				const float l = (fl >= 0 ? sample(f, fl, i, channels) : sample(f, 0, i, channels)) + c + (sl >= 0 ? sample(f, sl, i, channels) * k_side : 0.0f);
				const float r = (fr >= 0 ? sample(f, fr, i, channels) : sample(f, 1, i, channels)) + c + (sr >= 0 ? sample(f, sr, i, channels) * k_side : 0.0f);
				const float scale = 1.0f / (1.0f + k_side + k_side);
				out.push_back(l * scale);
				out.push_back(r * scale);
			}

			return true;
		}

		// Linear resampling of interleaved stereo from `rate` to k_rate (AC3 is 48, 44.1 or 32 kHz; the firmware's is 48).
		std::vector<float> to_rate(const std::vector<float>& in, unsigned rate)
		{
			if (rate == k_rate || in.size() < 4)
			{
				return in;
			}

			const size_t frames_in = in.size() / 2;
			const size_t frames_out = static_cast<size_t>(static_cast<double>(frames_in) * k_rate / rate);
			std::vector<float> out(frames_out * 2);

			for (size_t i = 0; i < frames_out; i++)
			{
				const double pos = static_cast<double>(i) * rate / k_rate;
				const size_t a = std::min(static_cast<size_t>(pos), frames_in - 1);
				const size_t b = std::min(a + 1, frames_in - 1);
				const float t = static_cast<float>(pos - static_cast<double>(a));
				out[i * 2] = in[a * 2] + (in[b * 2] - in[a * 2]) * t;
				out[i * 2 + 1] = in[a * 2 + 1] + (in[b * 2 + 1] - in[a * 2 + 1]) * t;
			}

			return out;
		}

		struct ffmpeg_state
		{
			AVCodecParserContext* parser = nullptr;
			AVCodecContext* ctx = nullptr;
			AVPacket* pkt = nullptr;
			AVFrame* frame = nullptr;

			~ffmpeg_state()
			{
				av_frame_free(&frame);
				av_packet_free(&pkt);
				avcodec_free_context(&ctx);

				if (parser)
				{
					av_parser_close(parser);
				}
			}
		};
	}

	std::vector<float> decode_ac3(const uint8_t* data, size_t size, std::string& error)
	{
		std::vector<float> out;

		if (!data || size == 0 || size > (64u << 20))
		{
			error = "no data";
			return out;
		}

		const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_AC3);

		if (!codec)
		{
			error = "this build's FFmpeg has no AC3 decoder";
			return out;
		}

		ffmpeg_state s;
		s.parser = av_parser_init(AV_CODEC_ID_AC3);
		s.ctx = avcodec_alloc_context3(codec);
		s.pkt = av_packet_alloc();
		s.frame = av_frame_alloc();

		if (!s.parser || !s.ctx || !s.pkt || !s.frame)
		{
			error = "FFmpeg's AC3 parser or decoder could not be made";
			return out;
		}

		// The decoder mixes a 5.1 stream down to stereo itself when asked (its "downmix" option); append_stereo does it otherwise.
		const AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
		av_opt_set_chlayout(s.ctx, "downmix", &stereo, AV_OPT_SEARCH_CHILDREN);

		if (avcodec_open2(s.ctx, codec, nullptr) < 0)
		{
			error = "FFmpeg's AC3 decoder could not be opened";
			return out;
		}

		// (the decoder reads up to AV_INPUT_BUFFER_PADDING_SIZE bytes past a packet: the bytes are copied with zeros after them)
		std::vector<uint8_t> buf(size + AV_INPUT_BUFFER_PADDING_SIZE, 0);
		std::memcpy(buf.data(), data, size);
		const uint8_t* p = buf.data();
		int left = static_cast<int>(size);
		int rate = 0;
		int frames = 0, refused = 0;
		bool unreadable = false;

		const auto receive = [&]()
		{
			while (avcodec_receive_frame(s.ctx, s.frame) == 0)
			{
				if (rate == 0)
				{
					rate = s.frame->sample_rate;
				}

				// (a stream whose rate changes midway is not the firmware's: the frames at another rate are left out)
				if (s.frame->sample_rate == rate && !append_stereo(s.frame, out))
				{
					unreadable = true;
				}

				frames++;
				av_frame_unref(s.frame);
			}
		};

		const auto send = [&](uint8_t* pkt_data, int pkt_size)
		{
			s.pkt->data = pkt_data;
			s.pkt->size = pkt_size;

			if (avcodec_send_packet(s.ctx, s.pkt) < 0)
			{
				refused++;
				return;
			}

			receive();
		};

		while (left > 0)
		{
			uint8_t* pkt_data = nullptr;
			int pkt_size = 0;
			const int used = av_parser_parse2(s.parser, s.ctx, &pkt_data, &pkt_size, p, left, AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);

			if (used < 0)
			{
				break;
			}

			p += used;
			left -= used;

			if (pkt_size > 0)
			{
				send(pkt_data, pkt_size);
			}
			else if (used == 0)
			{
				break; // (no progress)
			}
		}

		// The parser's last frame, then what the decoder still holds.
		{
			uint8_t* pkt_data = nullptr;
			int pkt_size = 0;
			av_parser_parse2(s.parser, s.ctx, &pkt_data, &pkt_size, nullptr, 0, AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);

			if (pkt_size > 0)
			{
				send(pkt_data, pkt_size);
			}
		}

		avcodec_send_packet(s.ctx, nullptr);
		receive();

		if (unreadable)
		{
			error = "the decoder gave a sample format this cannot read";
			out.clear();
			return out;
		}

		if (out.empty() || rate <= 0)
		{
			error = frames == 0 ? "no AC3 frame in it" + (refused ? " (" + std::to_string(refused) + " refused)" : std::string()) : "the decoded frames were empty";
			out.clear();
			return out;
		}

		return to_rate(out, static_cast<unsigned>(rate));
	}

	std::vector<float> decode_wav(const uint8_t* data, size_t size, std::string& error)
	{
		const auto u16 = [&](size_t at) { return static_cast<unsigned>(data[at] | data[at + 1] << 8); };
		const auto u32 = [&](size_t at) { return static_cast<uint32_t>(data[at] | data[at + 1] << 8 | data[at + 2] << 16) | static_cast<uint32_t>(data[at + 3]) << 24; };

		if (!data || size < 12 || std::memcmp(data, "RIFF", 4) != 0 || std::memcmp(data + 8, "WAVE", 4) != 0)
		{
			error = "not a WAV file (no RIFF/WAVE header)";
			return {};
		}

		unsigned format = 0, channels = 0, rate = 0, bits = 0;
		uint32_t mask = 0;
		const uint8_t* pcm = nullptr;
		size_t pcm_size = 0;

		for (size_t at = 12; at + 8 <= size;)
		{
			const uint32_t len = u32(at + 4);
			const size_t body = at + 8;
			const size_t avail = std::min<size_t>(len, size - body);

			if (std::memcmp(data + at, "fmt ", 4) == 0 && avail >= 16)
			{
				format = u16(body);
				channels = u16(body + 2);
				rate = u32(body + 4);
				bits = u16(body + 14);

				if (format == 0xFFFE && avail >= 26)
				{
					mask = u32(body + 20); // WAVE_FORMAT_EXTENSIBLE: the speakers, and its sub-format's first two bytes
					format = u16(body + 24);
				}
			}
			else if (std::memcmp(data + at, "data", 4) == 0)
			{
				pcm = data + body;
				pcm_size = avail; // (a data chunk cut short: what is there)
				break;
			}

			at = body + static_cast<size_t>(len) + (len & 1);
		}

		const bool known = (format == 1 && (bits == 8 || bits == 16 || bits == 24 || bits == 32)) || (format == 3 && bits == 32);

		if (!pcm || !known || channels == 0 || channels > 8 || rate < 8000 || rate > 192000)
		{
			error = !pcm ? "no data chunk" : "a WAV this cannot read (format " + std::to_string(format) + ", " + std::to_string(bits) + " bits, " +
				std::to_string(channels) + " channel(s), " + std::to_string(rate) + " Hz)";
			return {};
		}

		const size_t bytes = bits / 8;
		const size_t frames = pcm_size / (bytes * channels);

		const auto value = [&](size_t frame, unsigned ch) -> float
		{
			const uint8_t* q = pcm + (frame * channels + ch) * bytes;

			switch (bits)
			{
			case 8: return (static_cast<float>(q[0]) - 128.0f) / 128.0f;
			case 16: return static_cast<float>(static_cast<int16_t>(q[0] | q[1] << 8)) / 32768.0f;
			case 24: return static_cast<float>(static_cast<int32_t>(static_cast<uint32_t>(q[0] << 8 | q[1] << 16) | static_cast<uint32_t>(q[2]) << 24) >> 8) / 8388608.0f;
			default:
			{
				const uint32_t w = static_cast<uint32_t>(q[0] | q[1] << 8 | q[2] << 16) | static_cast<uint32_t>(q[3]) << 24;

				if (format == 3)
				{
					float f;
					std::memcpy(&f, &w, 4);
					return std::isfinite(f) ? f : 0.0f;
				}

				return static_cast<float>(static_cast<double>(static_cast<int32_t>(w)) / 2147483648.0);
			}
			}
		};

		std::vector<float> out(frames * 2);

		if (channels <= 2)
		{
			for (size_t i = 0; i < frames; i++)
			{
				out[i * 2] = value(i, 0);
				out[i * 2 + 1] = channels > 1 ? value(i, 1) : out[i * 2];
			}
		}
		else
		{
			// Each channel's speaker: the mask's bits in order (FL 0x1, FR 0x2, FC 0x4, LFE 0x8, BL 0x10, BR 0x20, FLC 0x40, FRC 0x80, BC 0x100,
			// SL 0x200, SR 0x400), else the WAV order for the count. Its share of each side: the fronts whole, the centres and surrounds at -3 dB,
			// the LFE none.
			constexpr uint32_t k_default_mask[9] = {0, 0x4, 0x3, 0x7, 0x33, 0x37, 0x3F, 0x70F, 0x63F};
			uint32_t speakers = mask ? mask : k_default_mask[channels];
			constexpr float k_m3 = 0.70710678f;
			std::vector<float> to_l(channels, 0.0f), to_r(channels, 0.0f);

			for (unsigned c = 0; c < channels; c++)
			{
				const uint32_t bit = speakers ? speakers & (~speakers + 1) : 0; // the lowest bit left
				speakers &= ~bit;

				switch (bit)
				{
				case 0x1: to_l[c] = 1.0f; break;
				case 0x2: to_r[c] = 1.0f; break;
				case 0x4: case 0x100: to_l[c] = to_r[c] = k_m3; break;
				case 0x10: case 0x200: case 0x40: to_l[c] = k_m3; break;
				case 0x20: case 0x400: case 0x80: to_r[c] = k_m3; break;
				case 0x8: break; // the LFE
				default: to_l[c] = to_r[c] = 0.5f; break; // (a speaker this does not place: on both sides)
				}
			}

			float loudest = 0.0f;

			for (size_t i = 0; i < frames; i++)
			{
				float l = 0.0f, r = 0.0f;

				for (unsigned c = 0; c < channels; c++)
				{
					if (to_l[c] != 0.0f || to_r[c] != 0.0f)
					{
						const float x = value(i, c);
						l += x * to_l[c];
						r += x * to_r[c];
					}
				}

				out[i * 2] = l;
				out[i * 2 + 1] = r;
				loudest = std::max(loudest, std::max(std::abs(l), std::abs(r)));
			}

			if (loudest > 1.0f)
			{
				for (float& x : out)
				{
					x /= loudest;
				}
			}
		}

		if (out.empty())
		{
			error = "the WAV holds no sound";
			return out;
		}

		return to_rate(out, rate);
	}

	std::vector<float> decode_sound(const uint8_t* data, size_t size, std::string& error)
	{
		return data && size >= 4 && std::memcmp(data, "RIFF", 4) == 0 ? decode_wav(data, size, error) : decode_ac3(data, size, error);
	}

	void trim(std::vector<float>& stereo, float max_seconds, float fade_out)
	{
		const size_t max_frames = static_cast<size_t>(std::max(0.0f, max_seconds) * static_cast<float>(k_rate));

		if (stereo.size() / 2 <= max_frames)
		{
			return;
		}

		stereo.resize(max_frames * 2);
		const size_t n = std::min(max_frames, static_cast<size_t>(std::max(0.0f, fade_out) * static_cast<float>(k_rate)));

		for (size_t i = 0; i < n; i++)
		{
			// (i counts back from the last sample, which is silent)
			const float g = static_cast<float>(i) / static_cast<float>(n);
			stereo[(max_frames - 1 - i) * 2] *= g;
			stereo[(max_frames - 1 - i) * 2 + 1] *= g;
		}
	}

	float onset(const std::vector<float>& stereo, float relative)
	{
		const float level = peak(stereo) * relative;

		if (level <= 0.0f)
		{
			return 0.0f;
		}

		for (size_t i = 0; i < stereo.size(); i++)
		{
			if (std::abs(stereo[i]) >= level)
			{
				return static_cast<float>(i / 2) / static_cast<float>(k_rate);
			}
		}

		return 0.0f;
	}

	float peak(const std::vector<float>& stereo)
	{
		float p = 0.0f;

		for (const float x : stereo)
		{
			p = std::max(p, std::abs(x));
		}

		return p;
	}

	std::vector<float> excerpt(const std::vector<float>& stereo, float from_seconds, float gain, float fade_in, float fade_out)
	{
		const size_t frames = stereo.size() / 2;
		const size_t from = static_cast<size_t>(std::max(0.0f, from_seconds) * static_cast<float>(k_rate));

		if (from >= frames)
		{
			return {};
		}

		const size_t n = frames - from;
		const size_t in_n = std::min(n, static_cast<size_t>(std::max(0.0f, fade_in) * static_cast<float>(k_rate)));
		const size_t out_n = std::min(n, static_cast<size_t>(std::max(0.0f, fade_out) * static_cast<float>(k_rate)));
		std::vector<float> out(n * 2);

		for (size_t i = 0; i < n; i++)
		{
			float g = gain;

			if (in_n && i < in_n)
			{
				g *= static_cast<float>(i) / static_cast<float>(in_n);
			}

			if (out_n && n - i <= out_n)
			{
				g *= static_cast<float>(n - 1 - i) / static_cast<float>(out_n);
			}

			out[i * 2] = stereo[(from + i) * 2] * g;
			out[i * 2 + 1] = stereo[(from + i) * 2 + 1] * g;
		}

		return out;
	}
}
