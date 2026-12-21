/*
Copyright (C) 2004 Andreas Kirsch

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.
*/
#include <math.h>
#ifdef __APPLE__
#include <pthread.h>
#include <pthread/qos.h>
#endif
#ifdef DP_SDL3
#include <SDL3/SDL.h>
#else
#include <SDL.h>
#endif

#include "quakedef.h"
#include "sound.h"
#ifdef CONFIG_VOIP
#include "snd_voip.h"
#ifdef DP_SDL3
static SDL_AudioStream *audio_capture_stream = NULL;
static SDL_Mutex *audio_capture_mutex = NULL;
#else
static int audio_device_capture = 0;
#endif
#endif

#include "snd_main.h"


static unsigned int sdlaudiotime = 0;
#ifdef DP_SDL3
static SDL_AudioStream *audio_stream = NULL;
static SDL_Mutex *audio_mutex = NULL;
#else
static int audio_device = 0;
#endif

// Fill output buffer from snd_renderbuffer (or mix directly when threaded)
// Note: SDL calls SDL_LockAudio() right before this function, so no need to lock the audio data here
static void Buffer_Callback (void *userdata, Uint8 *stream, int len)
{
	unsigned int factor, RequestedFrames, MaxFrames, FrameCount;
	unsigned int StartOffset, EndOffset;
#ifdef __APPLE__
	static qboolean audio_qos_set = false;
	if (!audio_qos_set)
	{
		pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
		audio_qos_set = true;
	}
#endif

	factor = snd_renderbuffer->format.channels * snd_renderbuffer->format.width;
	if ((unsigned int)len % factor != 0)
		Sys_Error("SDL sound: invalid buffer length passed to Buffer_Callback (%d bytes)\n", len);

	RequestedFrames = (unsigned int)len / factor;

	if (SndSys_LockRenderBuffer())
	{
		if (snd_usethreadedmixing)
		{
			S_MixToBuffer(stream, RequestedFrames);
			if (snd_blocked)
				memset(stream, snd_renderbuffer->format.width == 1 ? 0x80 : 0, len);
			SndSys_UnlockRenderBuffer();
			return;
		}
		// Transfert up to a chunk of samples from snd_renderbuffer to stream
		MaxFrames = snd_renderbuffer->endframe - snd_renderbuffer->startframe;
		if (MaxFrames > RequestedFrames)
			FrameCount = RequestedFrames;
		else
			FrameCount = MaxFrames;

		if (FrameCount < RequestedFrames)
		{
			memset(stream, 0, len);
		}
		StartOffset = snd_renderbuffer->startframe % snd_renderbuffer->maxframes;
		EndOffset = (snd_renderbuffer->startframe + FrameCount) % snd_renderbuffer->maxframes;
		if (StartOffset > EndOffset)  // if the buffer wraps
		{
			unsigned int PartialLength1, PartialLength2;

			PartialLength1 = (snd_renderbuffer->maxframes - StartOffset) * factor;
			memcpy(stream, &snd_renderbuffer->ring[StartOffset * factor], PartialLength1);

			PartialLength2 = FrameCount * factor - PartialLength1;
			memcpy(&stream[PartialLength1], &snd_renderbuffer->ring[0], PartialLength2);
		}
		else
			memcpy(stream, &snd_renderbuffer->ring[StartOffset * factor], FrameCount * factor);

		snd_renderbuffer->startframe += FrameCount;

		sdlaudiotime += RequestedFrames;

		SndSys_UnlockRenderBuffer();
	}
}

#ifdef DP_SDL3
static void SDLCALL Buffer_Callback_SDL3 (void *userdata, SDL_AudioStream *stream, int additional_amount, int total_amount)
{
	unsigned int factor;
	Uint8 buf[4096];

	if (!snd_renderbuffer || additional_amount <= 0)
		return;

	factor = snd_renderbuffer->format.channels * snd_renderbuffer->format.width;
	if (!factor)
		return;

	while (additional_amount > 0)
	{
		int chunk = additional_amount;
		if (chunk > (int)sizeof(buf))
			chunk = (int)sizeof(buf);
		chunk = (chunk / (int)factor) * (int)factor;
		if (chunk <= 0)
			chunk = (int)factor;
		Buffer_Callback(userdata, buf, chunk);
		SDL_PutAudioStreamData(stream, buf, chunk);
		additional_amount -= chunk;
	}
}
#endif

#ifdef CONFIG_VOIP
#ifdef DP_SDL3
static void SDLCALL Buffer_Capture_Callback (void *userdata, SDL_AudioStream *stream, int additional_amount, int total_amount)
{
	Uint8 buf[4096];

	while (additional_amount > 0)
	{
		int want = additional_amount > (int)sizeof(buf) ? (int)sizeof(buf) : additional_amount;
		int got = SDL_GetAudioStreamData(stream, buf, want);
		if (got <= 0)
			break;
		if (audio_capture_mutex)
			SDL_LockMutex(audio_capture_mutex);
		S_VOIP_Capture_Callback(buf, got);
		if (audio_capture_mutex)
			SDL_UnlockMutex(audio_capture_mutex);
		additional_amount -= got;
	}
}

static void Snd_OpenInputDevice(SDL_AudioDeviceID devid)
{
	SDL_AudioSpec wantspec;
	wantspec.freq = VOIP_FREQ;
	wantspec.format = (VOIP_WIDTH == 2 ? SDL_AUDIO_S16 : SDL_AUDIO_U8);
	wantspec.channels = VOIP_CHANNELS;
	S_VOIP_Stop();
	S_Echo_Stop();
	if (audio_capture_stream)
	{
		SDL_DestroyAudioStream(audio_capture_stream);
		audio_capture_stream = NULL;
	}
	if (!audio_capture_mutex)
		audio_capture_mutex = SDL_CreateMutex();
	audio_capture_stream = SDL_OpenAudioDeviceStream(devid, &wantspec, Buffer_Capture_Callback, NULL);
	if (!audio_capture_stream)
	{
		Con_Printf("Failed to open the audio capture device! (%s)\n", SDL_GetError());
	}
	else
	{
		Con_Printf("Obtained audio capture specification:\n"
					"   Channels  : %i\n"
					"   Format    : 0x%X\n"
					"   Frequency : %i\n",
					wantspec.channels, wantspec.format, wantspec.freq);
	}
}

static void Snd_ListInputDevices_f(void)
{
	int i, n = 0;
	SDL_AudioDeviceID *devs = SDL_GetAudioRecordingDevices(&n);
	if (devs)
	{
		for (i = 0; i < n; i++)
			Con_Printf("%i: %s\n", i, SDL_GetAudioDeviceName(devs[i]));
		SDL_free(devs);
	}
}

static void Snd_SetInputDevice_f(void)
{
	int i, n = 0;
	SDL_AudioDeviceID *devs;
	SDL_AudioDeviceID chosen = SDL_AUDIO_DEVICE_DEFAULT_RECORDING;
	if (Cmd_Argc() != 2)
	{
		Con_Printf("Usage: %s <device number>\n", Cmd_Argv(0));
		return;
	}
	i = atoi(Cmd_Argv(1));
	devs = SDL_GetAudioRecordingDevices(&n);
	if (devs && i >= 0 && i < n)
		chosen = devs[i];
	else
		Con_Printf("There is no device %i, use default input device. Check snd_list_input_devices for available devices\n", i);
	if (devs)
		SDL_free(devs);
	Snd_OpenInputDevice(chosen);
}
#else
static void Buffer_Capture_Callback (void *userdata, Uint8 *stream, int len)
{
	S_VOIP_Capture_Callback(stream, len);
}

static void Snd_OpenInputDevice(const char *name)
{
	SDL_AudioSpec wantspec;
	SDL_AudioSpec obtainspec;
	wantspec.callback = Buffer_Capture_Callback;
	wantspec.userdata = NULL;
	wantspec.freq = VOIP_FREQ;
	wantspec.format = (VOIP_WIDTH == 2 ? AUDIO_S16SYS : AUDIO_U8);
	wantspec.channels = VOIP_CHANNELS;
	wantspec.samples = 2048;  // needs to be a power of 2 on some platforms.
	S_VOIP_Stop();
	S_Echo_Stop();
	if ((audio_device_capture = SDL_OpenAudioDevice(name, 1, &wantspec, &obtainspec, 0)) == 0)
	{
		Con_Printf( "Failed to open the audio capture device! (%s)\n", SDL_GetError() );
	}
	else
	{
		Con_Printf("Obtained audio capture specification:\n"
					"   Channels  : %i\n"
					"   Format    : 0x%X\n"
					"   Frequency : %i\n"
					"   Samples   : %i\n",
					obtainspec.channels, obtainspec.format, obtainspec.freq, obtainspec.samples);
		SDL_PauseAudioDevice(audio_device_capture, 1);
	}
}

static void Snd_ListInputDevices_f(void)
{
	int i, n;
	n = SDL_GetNumAudioDevices(true);
	for (i = 0; i < n; i++)
	{
		Con_Printf("%i: %s\n", i, SDL_GetAudioDeviceName(i, true));
	}
}

static void Snd_SetInputDevice_f(void)
{
	int i;
	const char *name;
	if (Cmd_Argc() != 2)
	{
		Con_Printf("Usage: %s <device number>\n", Cmd_Argv(0));
		return;
	}
	i = atoi(Cmd_Argv(1));
	SDL_CloseAudioDevice(audio_device_capture);
	name = SDL_GetAudioDeviceName(i, true);
	if (!name)
	{
		Con_Printf("There is no device %i, use default input device. Check snd_list_input_devices for available devices\n", i);
	}
	Snd_OpenInputDevice(name);
}
#endif
#endif

/*
====================
SndSys_Init

Create "snd_renderbuffer" with the proper sound format if the call is successful
May return a suggested format if the requested format isn't available
====================
*/
qboolean SndSys_Init (const snd_format_t* requested, snd_format_t* suggested)
{
#ifdef DP_SDL3
	SDL_AudioSpec wantspec;

	snd_threaded = false;

	#ifdef CONFIG_VOIP
	Cmd_AddCommand("snd_list_input_devices", Snd_ListInputDevices_f, "list input audio devices");
	Cmd_AddCommand("snd_set_input_device", Snd_SetInputDevice_f, "set input audio device");
	#endif

	Con_DPrint ("SndSys_Init: using the SDL3 module\n");

	if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
		Con_Printf("Initializing the SDL3 Audio subsystem failed! (%s)\n", SDL_GetError());
		return false;
	}

	wantspec.freq = requested->speed;
	wantspec.format = ((requested->width == 1) ? SDL_AUDIO_U8 : SDL_AUDIO_S16);
	wantspec.channels = requested->channels;

	Con_Printf("Wanted audio Specification (SDL3):\n"
				"\tChannels  : %i\n"
				"\tFormat    : 0x%X\n"
				"\tFrequency : %i\n",
				wantspec.channels, wantspec.format, wantspec.freq);

	audio_mutex = SDL_CreateMutex();
	if (!audio_mutex)
	{
		Con_Printf("Failed to create SDL3 audio mutex! (%s)\n", SDL_GetError());
		return false;
	}

	snd_renderbuffer = Snd_CreateRingBuffer(requested, 0, NULL);
	if (snd_channellayout.integer == SND_CHANNELLAYOUT_AUTO)
		Cvar_SetValueQuick (&snd_channellayout, SND_CHANNELLAYOUT_STANDARD);

	sdlaudiotime = 0;

	audio_stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &wantspec, Buffer_Callback_SDL3, NULL);
	if (!audio_stream)
	{
		Con_Printf("Failed to open the SDL3 audio device! (%s)\n", SDL_GetError());
		Mem_Free(snd_renderbuffer->ring);
		Mem_Free(snd_renderbuffer);
		snd_renderbuffer = NULL;
		SDL_DestroyMutex(audio_mutex);
		audio_mutex = NULL;
		return false;
	}

	#ifdef CONFIG_VOIP
	Snd_OpenInputDevice(SDL_AUDIO_DEVICE_DEFAULT_RECORDING);
	#endif

	snd_threaded = true;
	SDL_ResumeAudioStreamDevice(audio_stream);
	return true;
#else
	unsigned int buffersize;
	SDL_AudioSpec wantspec;
	SDL_AudioSpec obtainspec;

	snd_threaded = false;

	#ifdef CONFIG_VOIP
	Cmd_AddCommand("snd_list_input_devices", Snd_ListInputDevices_f, "list input audio devices");
	Cmd_AddCommand("snd_set_input_device", Snd_SetInputDevice_f, "set input audio device");
	#endif

	Con_DPrint ("SndSys_Init: using the SDL module\n");

	// Init the SDL Audio subsystem
	if( SDL_InitSubSystem( SDL_INIT_AUDIO ) ) {
		Con_Print( "Initializing the SDL Audio subsystem failed!\n" );
		return false;
	}

	buffersize = (unsigned int)ceil((double)requested->speed / 25.0); // 2048 bytes on 24kHz to 48kHz

	// Init the SDL Audio subsystem
	wantspec.callback = Buffer_Callback;
	wantspec.userdata = NULL;
	wantspec.freq = requested->speed;
	wantspec.format = ((requested->width == 1) ? AUDIO_U8 : AUDIO_S16SYS);
	wantspec.channels = requested->channels;
	wantspec.samples = CeilPowerOf2(buffersize);  // needs to be a power of 2 on some platforms.

	Con_Printf("Wanted audio Specification:\n"
				"\tChannels  : %i\n"
				"\tFormat    : 0x%X\n"
				"\tFrequency : %i\n"
				"\tSamples   : %i\n",
				wantspec.channels, wantspec.format, wantspec.freq, wantspec.samples);

	if ((audio_device = SDL_OpenAudioDevice(NULL, 0, &wantspec, &obtainspec, 0)) == 0)
	{
		Con_Printf( "Failed to open the audio device! (%s)\n", SDL_GetError() );
		return false;
	}
	Con_Printf("Obtained audio specification:\n"
				"    Channels  : %i\n"
				"    Format    : 0x%X\n"
				"    Frequency : %i\n"
				"    Samples   : %i\n",
				obtainspec.channels, obtainspec.format, obtainspec.freq, obtainspec.samples);

	// If we haven't obtained what we wanted
	if (wantspec.freq != obtainspec.freq ||
		wantspec.format != obtainspec.format ||
		wantspec.channels != obtainspec.channels)
	{
		SDL_CloseAudioDevice(audio_device);
		// Pass the obtained format as a suggested format
		if (suggested != NULL)
		{
			suggested->speed = obtainspec.freq;
			// FIXME: check the format more carefully. There are plenty of unsupported cases
			suggested->width = ((obtainspec.format == AUDIO_U8) ? 1 : 2);
			suggested->channels = obtainspec.channels;
		}

		return false;
	}
	#ifdef CONFIG_VOIP
	Snd_OpenInputDevice(NULL);
	#endif

	snd_threaded = true;

	snd_renderbuffer = Snd_CreateRingBuffer(requested, 0, NULL);
	if (snd_channellayout.integer == SND_CHANNELLAYOUT_AUTO)
		Cvar_SetValueQuick (&snd_channellayout, SND_CHANNELLAYOUT_STANDARD);

	sdlaudiotime = 0;
	SDL_PauseAudioDevice(audio_device, 0);
	return true;
#endif
}


/*
====================
SndSys_Shutdown

Stop the sound card, delete "snd_renderbuffer" and free its other resources
====================
*/
void SndSys_Shutdown(void)
{
#ifdef DP_SDL3
	if (audio_stream) {
		SDL_DestroyAudioStream(audio_stream);
		audio_stream = NULL;
	}
	if (audio_mutex) {
		SDL_DestroyMutex(audio_mutex);
		audio_mutex = NULL;
	}
	#ifdef CONFIG_VOIP
	if (audio_capture_stream) {
		S_VOIP_Stop();
		SDL_DestroyAudioStream(audio_capture_stream);
		audio_capture_stream = NULL;
	}
	if (audio_capture_mutex) {
		SDL_DestroyMutex(audio_capture_mutex);
		audio_capture_mutex = NULL;
	}
	#endif
#else
	if (audio_device > 0) {
		SDL_CloseAudioDevice(audio_device);
		audio_device = 0;
	}
	#ifdef CONFIG_VOIP
	if (audio_device_capture > 0) {
		S_VOIP_Stop();
		SDL_CloseAudioDevice(audio_device_capture);
		audio_device_capture = 0;
	}
	#endif
#endif
	if (snd_renderbuffer != NULL)
	{
		Mem_Free(snd_renderbuffer->ring);
		Mem_Free(snd_renderbuffer);
		snd_renderbuffer = NULL;
	}
}


/*
====================
SndSys_Submit

Submit the contents of "snd_renderbuffer" to the sound card
====================
*/
void SndSys_Submit (void)
{
	// Nothing to do here (this sound module is callback-based)
}


/*
====================
SndSys_GetSoundTime

Returns the number of sample frames consumed since the sound started
====================
*/
unsigned int SndSys_GetSoundTime (void)
{
	return sdlaudiotime;
}


/*
====================
SndSys_LockRenderBuffer

Get the exclusive lock on "snd_renderbuffer"
====================
*/
qboolean SndSys_LockRenderBuffer (void)
{
#ifdef DP_SDL3
	if (audio_mutex)
		SDL_LockMutex(audio_mutex);
#else
	SDL_LockAudioDevice(audio_device);
#endif
	return true;
}


/*
====================
SndSys_UnlockRenderBuffer

Release the exclusive lock on "snd_renderbuffer"
====================
*/
void SndSys_UnlockRenderBuffer (void)
{
#ifdef DP_SDL3
	if (audio_mutex)
		SDL_UnlockMutex(audio_mutex);
#else
	SDL_UnlockAudioDevice(audio_device);
#endif
}

#ifdef CONFIG_VOIP
/*
====================
SndSys_LockCapture

Get the exclusive lock on capture stream
====================
*/
qboolean SndSys_LockCapture (void)
{
#ifdef DP_SDL3
	if (audio_capture_mutex)
		SDL_LockMutex(audio_capture_mutex);
#else
	SDL_LockAudioDevice(audio_device_capture);
#endif
	return true;
}

/*
====================
SndSys_UnlockCapture

Release the exclusive lock on capture stream
====================
*/
void SndSys_UnlockCapture (void)
{
#ifdef DP_SDL3
	if (audio_capture_mutex)
		SDL_UnlockMutex(audio_capture_mutex);
#else
	SDL_UnlockAudioDevice(audio_device_capture);
#endif
}

/*
====================
SndSys_PauseCapture

Pause capture stream
====================
*/
void SndSys_PauseCapture (void)
{
#ifdef DP_SDL3
	if (audio_capture_stream)
		SDL_PauseAudioStreamDevice(audio_capture_stream);
#else
	SDL_PauseAudioDevice(audio_device_capture, true);
#endif
}

/*
====================
SndSys_UnpauseCapture

Unpause capture stream
====================
*/
void SndSys_UnpauseCapture (void)
{
#ifdef DP_SDL3
	if (audio_capture_stream)
		SDL_ResumeAudioStreamDevice(audio_capture_stream);
#else
	SDL_PauseAudioDevice(audio_device_capture, false);
#endif
}

/*
====================
SndSys_CaptureAvailable

Indicate that capture is available
====================
*/
qboolean SndSys_CaptureAvailable (void)
{
#ifdef DP_SDL3
	return audio_capture_stream != NULL;
#else
	return audio_device_capture != 0;
#endif
}
#endif

/*
====================
SndSys_SendKeyEvents

Send keyboard events originating from the sound system (e.g. MIDI)
====================
*/
void SndSys_SendKeyEvents(void)
{
	// not supported
}
