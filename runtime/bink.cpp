// binkw32.dll: RAD Bink 1 movies for the render driver (intro, cut-scenes, the menu's attract movie).
//
// The driver runs the playback loop itself: BinkOpen, then until FrameNum == Frames: BinkWait (time for the next
// frame?), BinkDoFrame, BinkCopyToBufferRect into a locked texture, its own Present, BinkNextFrame; a key or
// mouse button ends it. Bink would play the soundtrack through DirectSound itself (BinkSetSoundSystem); here the
// sound goes to the runtime's mixer (dsound_host.h).
// Decoding: FFmpeg's Bink video / audio decoders and Bink demuxer (built for the APK in CI, MP2_FFMPEG). Without
// them BinkOpen fails, which the driver handles as "no movie".
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <vector>

#include "dsound_host.h"
#include "rt.h"

#ifdef MP2_FFMPEG
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
}
#endif

#define BK "binkw32.dll"
using namespace rt;

#ifdef MP2_FFMPEG
namespace
{
// the start of RAD's BINK structure, as far as the driver reads it
enum { B_WIDTH = 0, B_HEIGHT = 4, B_FRAMES = 8, B_FRAMENUM = 12, B_LASTFRAMENUM = 16, B_FRAMERATE = 20, B_FRAMERATEDIV = 24, B_SIZE = 0x200 };

struct Movie
{
	uint32_t guest = 0;
	AVFormatContext* fmt = nullptr;
	AVCodecContext* vdec = nullptr;
	AVCodecContext* adec = nullptr;
	int vs = -1, as = -1;
	AVFrame* frame = nullptr;    // the current picture
	AVFrame* afr = nullptr;
	AVPacket* pkt = nullptr;
	bool haveFrame = false, eof = false;
	double fps = 25;
	uint32_t frames = 0, frameNum = 1;
	std::chrono::steady_clock::time_point start;
	void* sound = nullptr;
	std::vector<int16_t> pcm;
};
std::mutex mu;
std::map<uint32_t, Movie*> movies;

Movie* movieOf(uint32_t g) { std::lock_guard<std::mutex> l(mu); auto it = movies.find(g); return it == movies.end() ? nullptr : it->second; }

void playAudio(Movie* m)
{
	if (!m->adec) return;
	while (avcodec_receive_frame(m->adec, m->afr) == 0)
	{
		int ch = m->afr->ch_layout.nb_channels, n = m->afr->nb_samples;
		if (!m->sound) m->sound = dsound::streamOpen(m->afr->sample_rate, ch);
		int outCh = std::min(ch, 2);
		m->pcm.resize((size_t)n * outCh);
		for (int i = 0; i < n; i++)
			for (int c = 0; c < outCh; c++)
			{
				float v;
				switch (m->afr->format)
				{
				case AV_SAMPLE_FMT_FLTP: v = ((const float*)m->afr->extended_data[c])[i]; break;
				case AV_SAMPLE_FMT_FLT: v = ((const float*)m->afr->extended_data[0])[i * ch + c]; break;
				case AV_SAMPLE_FMT_S16P: v = ((const int16_t*)m->afr->extended_data[c])[i] / 32768.f; break;
				case AV_SAMPLE_FMT_S16: v = ((const int16_t*)m->afr->extended_data[0])[i * ch + c] / 32768.f; break;
				default: v = 0; break;
				}
				m->pcm[(size_t)i * outCh + c] = (int16_t)std::max(-32768.f, std::min(32767.f, v * 32767.f));
			}
		dsound::streamWrite(m->sound, m->pcm.data(), n);
	}
}

// decodes the next picture (sound packets on the way go to the mixer)
bool decodeFrame(Movie* m)
{
	for (;;)
	{
		int r = avcodec_receive_frame(m->vdec, m->frame);
		if (r == 0) { m->haveFrame = true; return true; }
		if (r != AVERROR(EAGAIN) || m->eof) return false;
		if (av_read_frame(m->fmt, m->pkt) < 0)
		{
			m->eof = true;
			avcodec_send_packet(m->vdec, nullptr);
			continue;
		}
		if (m->pkt->stream_index == m->vs) avcodec_send_packet(m->vdec, m->pkt);
		else if (m->pkt->stream_index == m->as && m->adec) { avcodec_send_packet(m->adec, m->pkt); playAudio(m); }
		av_packet_unref(m->pkt);
	}
}

void closeMovie(Movie* m)
{
	if (m->sound) dsound::streamClose(m->sound);
	av_frame_free(&m->frame);
	av_frame_free(&m->afr);
	av_packet_free(&m->pkt);
	avcodec_free_context(&m->vdec);
	avcodec_free_context(&m->adec);
	avformat_close_input(&m->fmt);
	if (m->guest) gfree(m->guest);
	delete m;
}

inline uint8_t clamp8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }
}

IMP_ID(BK, "_BinkOpen@8", BinkOpen, 8)
{
	std::string win = gstr(ARG(0)), path = hostPath(win);
	Movie* m = new Movie;
	if (avformat_open_input(&m->fmt, path.c_str(), nullptr, nullptr) < 0 || avformat_find_stream_info(m->fmt, nullptr) < 0)
	{
		log("bink: cannot open '%s' (%s)", ansiToUtf8(win).c_str(), path.c_str());
		if (m->fmt) avformat_close_input(&m->fmt);
		delete m;
		SET(0);
		return;
	}
	m->vs = av_find_best_stream(m->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
	m->as = av_find_best_stream(m->fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
	auto open = [&](int idx) -> AVCodecContext* {
		if (idx < 0) return nullptr;
		AVStream* s = m->fmt->streams[idx];
		const AVCodec* c = avcodec_find_decoder(s->codecpar->codec_id);
		if (!c) return nullptr;
		AVCodecContext* ctx = avcodec_alloc_context3(c);
		avcodec_parameters_to_context(ctx, s->codecpar);
		if (avcodec_open2(ctx, c, nullptr) < 0) { avcodec_free_context(&ctx); return nullptr; }
		return ctx;
	};
	m->vdec = open(m->vs);
	m->adec = open(m->as);
	if (!m->vdec) { log("bink: '%s' has no video the decoder knows", ansiToUtf8(win).c_str()); closeMovie(m); SET(0); return; }
	AVStream* vst = m->fmt->streams[m->vs];
	AVRational fr = vst->avg_frame_rate.num ? vst->avg_frame_rate : vst->r_frame_rate;
	m->fps = fr.num && fr.den ? av_q2d(fr) : 25.0;
	m->frames = vst->nb_frames > 0 ? (uint32_t)vst->nb_frames : (uint32_t)std::max<int64_t>(1, (int64_t)(av_q2d(vst->time_base) * vst->duration * m->fps));
	m->frame = av_frame_alloc();
	m->afr = av_frame_alloc();
	m->pkt = av_packet_alloc();
	m->guest = gmalloc(B_SIZE);
	memset(guest::host(m->guest), 0, B_SIZE);
	guest::store<uint32_t>(m->guest + B_WIDTH, (uint32_t)m->vdec->width);
	guest::store<uint32_t>(m->guest + B_HEIGHT, (uint32_t)m->vdec->height);
	guest::store<uint32_t>(m->guest + B_FRAMES, m->frames);
	guest::store<uint32_t>(m->guest + B_FRAMENUM, 1);
	guest::store<uint32_t>(m->guest + B_FRAMERATE, (uint32_t)(fr.num ? fr.num : 25));
	guest::store<uint32_t>(m->guest + B_FRAMERATEDIV, (uint32_t)(fr.den ? fr.den : 1));
	m->start = std::chrono::steady_clock::now();
	{ std::lock_guard<std::mutex> l(mu); movies[m->guest] = m; }
	log("bink: '%s' %dx%d, %u frames at %.2f fps%s", ansiToUtf8(win).c_str(), m->vdec->width, m->vdec->height, m->frames, m->fps, m->adec ? ", with sound" : "");
	SET(m->guest);
}

IMP_ID(BK, "_BinkClose@4", BinkClose, 4)
{
	Movie* m = movieOf(ARG(0));
	if (m) { { std::lock_guard<std::mutex> l(mu); movies.erase(m->guest); } closeMovie(m); }
	SET(0);
}

IMP_ID(BK, "_BinkDoFrame@4", BinkDoFrame, 4)
{
	Movie* m = movieOf(ARG(0));
	if (m && !decodeFrame(m)) { m->haveFrame = false; }
	SET(0);
}

IMP_ID(BK, "_BinkNextFrame@4", BinkNextFrame, 4)
{
	Movie* m = movieOf(ARG(0));
	if (m)
	{
		m->frameNum++;
		if (m->eof && !m->haveFrame) m->frameNum = m->frames;   // the file ended early: let the driver finish
		guest::store<uint32_t>(m->guest + B_LASTFRAMENUM, m->frameNum - 1);
		guest::store<uint32_t>(m->guest + B_FRAMENUM, std::min(m->frameNum, m->frames));
	}
	SET(0);
}

// 1: not yet time for the next frame
IMP_ID(BK, "_BinkWait@4", BinkWait, 4)
{
	Movie* m = movieOf(ARG(0));
	if (!m) { SET(0); return; }
	double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - m->start).count();
	SET(t * m->fps < (double)(m->frameNum - 1) ? 1 : 0);
}

// BinkCopyToBufferRect(bink, dest, destPitch, destHeight, destX, destY, srcX, srcY, srcW, srcH, flags)
IMP_ID(BK, "_BinkCopyToBufferRect@44", BinkCopyToBufferRect, 44)
{
	Movie* m = movieOf(ARG(0));
	if (!m || !m->haveFrame || !ARG(1)) { SET(0); return; }
	AVFrame* f = m->frame;
	uint32_t dest = ARG(1), pitch = ARG(2), dh = ARG(3), dx = ARG(4), dy = ARG(5), sx = ARG(6), sy = ARG(7), sw = ARG(8), shh = ARG(9), flags = ARG(10);
	uint32_t type = flags & 0xf;
	int bpp = (type == 3 || type == 4 || type == 5 || type == 6) ? 4 : (type == 1 || type == 2) ? 3 : 2;
	sw = std::min<uint32_t>(sw, (uint32_t)f->width - std::min<uint32_t>(sx, (uint32_t)f->width));
	shh = std::min<uint32_t>(shh, (uint32_t)f->height - std::min<uint32_t>(sy, (uint32_t)f->height));
	bool yuv = f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVA420P;
	if (!yuv) { static int n = 0; if (n++ < 3) log("bink: picture format %d not converted", f->format); SET(0); return; }
	for (uint32_t y = 0; y < shh && dy + y < dh; y++)
	{
		uint32_t syy = sy + y;
		const uint8_t* Y = f->data[0] + (size_t)syy * f->linesize[0];
		const uint8_t* U = f->data[1] + (size_t)(syy / 2) * f->linesize[1];
		const uint8_t* V = f->data[2] + (size_t)(syy / 2) * f->linesize[2];
		const uint8_t* A = f->format == AV_PIX_FMT_YUVA420P ? f->data[3] + (size_t)syy * f->linesize[3] : nullptr;
		uint8_t* o = (uint8_t*)guest::host(dest + (dy + y) * pitch + dx * (uint32_t)bpp);
		for (uint32_t x = 0; x < sw; x++)
		{
			uint32_t sxx = sx + x;
			int yy = Y[sxx], u = U[sxx / 2] - 128, v = V[sxx / 2] - 128;
			// full-range BT.601 (Bink's own conversion is the JPEG one)
			uint8_t r = clamp8(yy + ((91881 * v) >> 16)), g = clamp8(yy - ((22554 * u + 46802 * v) >> 16)), b = clamp8(yy + ((116130 * u) >> 16));
			uint8_t a = A ? A[sxx] : 255;
			switch (type)
			{
			case 3: case 5: o[0] = b; o[1] = g; o[2] = r; o[3] = a; o += 4; break;        // BGRX / BGRA (D3D X8R8G8B8 / A8R8G8B8)
			case 4: case 6: o[0] = r; o[1] = g; o[2] = b; o[3] = a; o += 4; break;
			case 1: o[0] = b; o[1] = g; o[2] = r; o += 3; break;
			case 2: o[0] = r; o[1] = g; o[2] = b; o += 3; break;
			case 7: { uint16_t p = (uint16_t)((a >> 4) << 12 | (r >> 4) << 8 | (g >> 4) << 4 | (b >> 4)); memcpy(o, &p, 2); o += 2; break; }
			case 8: { uint16_t p = (uint16_t)((a >> 7) << 15 | (r >> 3) << 10 | (g >> 3) << 5 | (b >> 3)); memcpy(o, &p, 2); o += 2; break; }
			case 9: { uint16_t p = (uint16_t)(1u << 15 | (r >> 3) << 10 | (g >> 3) << 5 | (b >> 3)); memcpy(o, &p, 2); o += 2; break; }
			default: { uint16_t p = (uint16_t)((r >> 3) << 11 | (g >> 2) << 5 | (b >> 3)); memcpy(o, &p, 2); o += 2; break; }   // 565
			}
		}
	}
	SET(0);
}

#else   // no FFmpeg (PC builds): no movies

IMP_ID(BK, "_BinkOpen@8", BinkOpen, 8)
{
	static int n = 0;
	if (n++ < 20) log("bink: BinkOpen('%s', %x): this build plays no movies, skipped", ansiToUtf8(gstr(ARG(0))).c_str(), ARG(1));
	SET(0);
}
IMP_ID(BK, "_BinkClose@4", BinkClose, 4) { SET(0); }
IMP_ID(BK, "_BinkNextFrame@4", BinkNextFrame, 4) { SET(0); }
IMP_ID(BK, "_BinkWait@4", BinkWait, 4) { SET(0); }
IMP_ID(BK, "_BinkDoFrame@4", BinkDoFrame, 4) { SET(0); }
IMP_ID(BK, "_BinkCopyToBufferRect@44", BinkCopyToBufferRect, 44) { SET(0); }
#endif

// the sound goes to the runtime's mixer: Bink's own DirectSound output is not used
IMP_ID(BK, "_BinkOpenDirectSound@4", BinkOpenDirectSound, 4) { SET(0); }
IMP_ID(BK, "_BinkSetSoundSystem@8", BinkSetSoundSystem, 8) { SET(1); }
IMP_ID(BK, "_BinkSetSoundTrack@8", BinkSetSoundTrack, 8) { SET(0); }
