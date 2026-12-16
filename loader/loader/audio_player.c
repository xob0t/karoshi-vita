/*
 * audio_player.c -- Streaming MP3 music player for GMS1 legacy PlayMP3/SetMP3Volume JNI bridge.
 */

#include <vitasdk.h>
#include <vitaGL.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <malloc.h>
#include <AL/al.h>
#include <AL/alc.h>
#include <mpg123.h>

#define CHUNK_SIZE 176400

#include "main.h"
#include "so_util.h"
#include "unzip.h"

static mpg123_handle *h = NULL;
static int inited = 0;
static volatile int is_playing = 0;
static volatile int is_paused = 0;
static uint8_t *mp3_buffer = NULL;
static int mp3_buffer_pos = 0;
static int mp3_size = 0;
static volatile uint8_t is_stereo = 1;
static volatile uint32_t samplerate = 48000;
static volatile float mp3_volume = 1.0f;
static ALuint al_buffers[2];
static int al_buffers_allocated = 0;
static ALuint al_source = 0xDEADBEEF;
static SceUID critical_section;
static uint8_t *audio_buffer = NULL;
static volatile int is_looping = 0;
extern char apk_path[256];

static ssize_t mp3_read(void *io, void *buffer, size_t nbyte) {
	(void)io;
	if (!mp3_buffer || mp3_buffer_pos >= mp3_size)
		return 0;
	if (mp3_buffer_pos + (int)nbyte > mp3_size)
		nbyte = (size_t)(mp3_size - mp3_buffer_pos);
	if (nbyte) {
		sceClibMemcpy(buffer, &mp3_buffer[mp3_buffer_pos], nbyte);
		mp3_buffer_pos += (int)nbyte;
	}
	return (ssize_t)nbyte;
}

static off_t mp3_seek(void *io, off_t offset, int seek_type) {
	(void)io;
	switch (seek_type) {
	case SEEK_SET:
		if (offset < 0)
			mp3_buffer_pos = 0;
		else if (offset < mp3_size)
			mp3_buffer_pos = (int)offset;
		else
			mp3_buffer_pos = mp3_size;
		return mp3_buffer_pos;
	case SEEK_CUR:
		if (mp3_buffer_pos + offset < mp3_size && mp3_buffer_pos + offset >= 0)
			mp3_buffer_pos += (int)offset;
		else if (mp3_buffer_pos + offset < 0)
			mp3_buffer_pos = 0;
		else
			mp3_buffer_pos = mp3_size;
		return mp3_buffer_pos;
	case SEEK_END:
		if (offset <= 0 && mp3_size + offset >= 0)
			mp3_buffer_pos = mp3_size + (int)offset;
		else
			mp3_buffer_pos = mp3_size;
		return mp3_buffer_pos;
	default:
		return -1;
	}
}

static void mp3_close(void *io) {
	(void)io;
	if (mp3_buffer) {
		vglFree(mp3_buffer);
		mp3_buffer = NULL;
	}
	mp3_size = 0;
	mp3_buffer_pos = 0;
}

static int mp3_fill(mpg123_handle *handle, uint8_t *buffer, int length, int loops) {
	size_t decoded = 0;
	int guard = 0;

	while ((int)decoded < length && guard++ < 64) {
		size_t done = 0;
		int err = mpg123_read(handle, buffer + decoded, (size_t)(length - (int)decoded), &done);
		decoded += done;
		if (err == MPG123_DONE || done == 0) {
			if (loops && decoded < (size_t)length) {
				if (mpg123_seek(handle, 0, SEEK_SET) < 0)
					break;
				continue;
			}
			break;
		}
		if (err != MPG123_OK && err != MPG123_NEW_FORMAT)
			break;
	}

	if ((int)decoded < length)
		sceClibMemset(buffer + decoded, 0, (size_t)(length - (int)decoded));

	return (int)decoded;
}

static int music_thread(unsigned int args, void *arg) {
	(void)args;
	(void)arg;
	uint8_t idx = 0;
	for (;;) {
		sceKernelWaitSema(critical_section, 1, NULL);
		if (is_playing && !is_paused && h && al_source != 0xDEADBEEF) {
			ALint processed = 0;
			alGetSourcei(al_source, AL_BUFFERS_PROCESSED, &processed);
			while (processed-- > 0) {
				ALuint buffer = 0;
				alSourceUnqueueBuffers(al_source, 1, &buffer);
				if (mp3_fill(h, audio_buffer + CHUNK_SIZE * idx, CHUNK_SIZE, is_looping) > 0) {
					alBufferData(buffer, is_stereo ? AL_FORMAT_STEREO16 : AL_FORMAT_MONO16,
						audio_buffer + CHUNK_SIZE * idx, CHUNK_SIZE, (ALsizei)samplerate);
					alSourceQueueBuffers(al_source, 1, &buffer);
					idx = (uint8_t)((idx + 1) % 2);
				} else {
					is_playing = 0;
					break;
				}
			}

			if (is_playing) {
				ALint state = 0;
				alGetSourcei(al_source, AL_SOURCE_STATE, &state);
				if (state != AL_PLAYING)
					alSourcePlay(al_source);
			}
		}
		sceKernelSignalSema(critical_section, 1);
		sceKernelDelayThread(10000);
	}
	return 0;
}

static void audio_player_init(void) {
	if (!inited) {
		mpg123_init();
		critical_section = sceKernelCreateSema("MP3 Critical Section", 0, 1, 1, NULL);
		SceUID musics_updater = sceKernelCreateThread("Musics Updater", &music_thread, 65, 0x10000, 0,
			worker_thread_cpu_mask(), NULL);
		sceKernelStartThread(musics_updater, 0, NULL);
		inited = 1;
	}
}

static void audio_player_stop_locked(void) {
	is_playing = 0;
	is_paused = 0;
	if (al_source != 0xDEADBEEF) {
		alSourceStop(al_source);
		ALint queued = 0;
		alGetSourcei(al_source, AL_BUFFERS_QUEUED, &queued);
		while (queued-- > 0) {
			ALuint buf = 0;
			alSourceUnqueueBuffers(al_source, 1, &buf);
		}
	}
	if (al_buffers_allocated) {
		alDeleteBuffers(2, al_buffers);
		al_buffers_allocated = 0;
	}
	if (h) {
		mpg123_close(h);
		mpg123_delete(h);
		h = NULL;
	}
	if (mp3_buffer) {
		vglFree(mp3_buffer);
		mp3_buffer = NULL;
		mp3_size = 0;
		mp3_buffer_pos = 0;
	}
}

void audio_player_stop(void) {
	if (!inited)
		return;
	sceKernelWaitSema(critical_section, 1, NULL);
	audio_player_stop_locked();
	sceKernelSignalSema(critical_section, 1);
}

static int apk_casecmp(unzFile file, const char *filename1, const char *filename2) {
	(void)file;
	return strcasecmp(filename1, filename2);
}

void audio_player_play(const char *path, int loop) {
	if (!path || !path[0])
		return;

	audio_player_init();

	// Sanitize resource name to lowercase with '_' replacing spaces, matching RunnerJNILib.PlayMP3
	char clean[256];
	size_t n = strlen(path);
	if (n >= sizeof(clean))
		n = sizeof(clean) - 1;
	for (size_t i = 0; i < n; i++) {
		unsigned char c = (unsigned char)path[i];
		clean[i] = (c == ' ') ? '_' : (char)tolower(c);
	}
	clean[n] = '\0';

	char fname[512];
	unzFile apk_file = unzOpen(apk_path);
	if (!apk_file) {
		debugPrintf("audio_player_play: failed to open %s\n", apk_path);
		return;
	}

	snprintf(fname, sizeof(fname), "res/raw/mp3_%s.mp3", clean);
	int found = (unzLocateFile(apk_file, fname, apk_casecmp) == UNZ_OK);
	if (!found) {
		snprintf(fname, sizeof(fname), "assets/%s.mp3", path);
		found = (unzLocateFile(apk_file, fname, apk_casecmp) == UNZ_OK);
	}
	if (!found) {
		debugPrintf("audio_player_play: track not found for '%s'\n", path);
		unzClose(apk_file);
		return;
	}

	unz_file_info file_info;
	if (unzGetCurrentFileInfo(apk_file, &file_info, NULL, 0, NULL, 0, NULL, 0) != UNZ_OK ||
		file_info.uncompressed_size == 0 ||
		unzOpenCurrentFile(apk_file) != UNZ_OK) {
		unzClose(apk_file);
		return;
	}

	int new_size = (int)file_info.uncompressed_size;
	uint8_t *new_buf = (uint8_t *)vglMalloc((size_t)new_size);
	if (!new_buf) {
		unzCloseCurrentFile(apk_file);
		unzClose(apk_file);
		return;
	}
	int done = 0;
	while (done < new_size) {
		int got = unzReadCurrentFile(apk_file, new_buf + done, (unsigned)(new_size - done));
		if (got <= 0)
			break;
		done += got;
	}
	unzCloseCurrentFile(apk_file);
	unzClose(apk_file);
	if (done != new_size) {
		vglFree(new_buf);
		return;
	}

	sceKernelWaitSema(critical_section, 1, NULL);
	audio_player_stop_locked();

	mp3_buffer = new_buf;
	mp3_size = new_size;
	mp3_buffer_pos = 0;

	h = mpg123_new(NULL, NULL);
	if (!h) {
		audio_player_stop_locked();
		sceKernelSignalSema(critical_section, 1);
		return;
	}
	mpg123_replace_reader_handle(h, mp3_read, mp3_seek, mp3_close);
	if (mpg123_open_handle(h, NULL) != MPG123_OK) {
		audio_player_stop_locked();
		sceKernelSignalSema(critical_section, 1);
		return;
	}

	long srate = 48000;
	int channels = 2, encoding = 0;
	mpg123_getformat(h, &srate, &channels, &encoding);
	mpg123_format_none(h);
	mpg123_format(h, srate, channels, MPG123_ENC_SIGNED_16);
	is_stereo = (channels > 1) ? 1 : 0;
	samplerate = (uint32_t)srate;

	alGenBuffers(2, al_buffers);
	al_buffers_allocated = 1;
	if (al_source == 0xDEADBEEF)
		alGenSources(1, &al_source);
	if (!audio_buffer) {
		audio_buffer = (uint8_t *)vglMalloc(CHUNK_SIZE * 2);
		if (!audio_buffer) {
			debugPrintf("audio_player_play: OOM allocating audio_buffer\n");
			audio_player_stop_locked();
			sceKernelSignalSema(critical_section, 1);
			return;
		}
	}

	is_looping = loop ? 1 : 0;
	ALenum fmt = is_stereo ? AL_FORMAT_STEREO16 : AL_FORMAT_MONO16;
	mp3_fill(h, audio_buffer, CHUNK_SIZE, is_looping);
	alBufferData(al_buffers[0], fmt, audio_buffer, CHUNK_SIZE, (ALsizei)samplerate);
	mp3_fill(h, audio_buffer + CHUNK_SIZE, CHUNK_SIZE, is_looping);
	alBufferData(al_buffers[1], fmt, audio_buffer + CHUNK_SIZE, CHUNK_SIZE, (ALsizei)samplerate);

	alSourcef(al_source, AL_PITCH, 1.0f);
	alSourcef(al_source, AL_GAIN, mp3_volume);
	alSource3f(al_source, AL_POSITION, 0, 0, 0);
	alSource3f(al_source, AL_VELOCITY, 0, 0, 0);
	alSourcei(al_source, AL_LOOPING, AL_FALSE);
	alSourcei(al_source, AL_SOURCE_RELATIVE, AL_TRUE);
	alSourceQueueBuffers(al_source, 2, al_buffers);
	alSourcePlay(al_source);

	is_playing = 1;
	is_paused = 0;
	sceKernelSignalSema(critical_section, 1);
	debugPrintf("audio_player_play: %s (loop=%d, %ldHz, %dch, vol=%.2f)\n",
		fname, loop, srate, channels, mp3_volume);
}

void audio_player_pause(void) {
	if (!inited)
		return;
	sceKernelWaitSema(critical_section, 1, NULL);
	if (is_playing && !is_paused && al_source != 0xDEADBEEF) {
		is_paused = 1;
		alSourcePause(al_source);
	}
	sceKernelSignalSema(critical_section, 1);
}

void audio_player_resume(void) {
	if (!inited)
		return;
	sceKernelWaitSema(critical_section, 1, NULL);
	if (is_playing && is_paused && al_source != 0xDEADBEEF) {
		is_paused = 0;
		alSourcePlay(al_source);
	}
	sceKernelSignalSema(critical_section, 1);
}

void audio_player_set_volume(float vol) {
	if (vol < 0.0f)
		vol = 0.0f;
	else if (vol > 1.0f)
		vol = 1.0f;
	mp3_volume = vol;
	if (!inited)
		return;
	sceKernelWaitSema(critical_section, 1, NULL);
	if (al_source != 0xDEADBEEF)
		alSourcef(al_source, AL_GAIN, mp3_volume);
	sceKernelSignalSema(critical_section, 1);
}

int audio_player_is_playing(void) {
	int r = 0;
	if (inited) {
		sceKernelWaitSema(critical_section, 1, NULL);
		r = is_playing && !is_paused;
		sceKernelSignalSema(critical_section, 1);
	}
	return r;
}
