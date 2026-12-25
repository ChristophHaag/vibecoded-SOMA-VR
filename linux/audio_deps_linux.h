#pragma once
/* Minimal Linux C declarations for FMOD Ex 4.44.62 and Steam Audio 4.8.x,
   used when compiling source/audio_s.c natively on Linux. */

#include <stddef.h>
#include <stdint.h>

#define F_CALLBACK
#define FMOD_OK 0
#define FMOD_ERR_INTERNAL 37
#define FMOD_3D 0x00000010u
#define FMOD_3D_HEADRELATIVE 0x00040000u

typedef int FMOD_RESULT;
typedef int FMOD_BOOL;
typedef unsigned int FMOD_MODE;
typedef int FMOD_SOUND_FORMAT;
typedef int FMOD_SOUND_TYPE;
typedef int FMOD_DSP_RESAMPLER;

typedef struct FMOD_SYSTEM FMOD_SYSTEM;
typedef struct FMOD_SOUND FMOD_SOUND;
typedef struct FMOD_CHANNEL FMOD_CHANNEL;
typedef struct FMOD_CHANNELGROUP FMOD_CHANNELGROUP;
typedef struct FMOD_DSP FMOD_DSP;
typedef struct FMOD_DSPCONNECTION FMOD_DSPCONNECTION;
typedef struct FMOD_DSP_PARAMETERDESC FMOD_DSP_PARAMETERDESC;

typedef struct FMOD_VECTOR {
    float x;
    float y;
    float z;
} FMOD_VECTOR;

typedef struct FMOD_DSP_STATE {
    FMOD_DSP* instance;
    void* plugindata;
    unsigned short speakermask;
} FMOD_DSP_STATE;

typedef FMOD_RESULT (*FMOD_DSP_CREATECALLBACK)(FMOD_DSP_STATE* dsp_state);
typedef FMOD_RESULT (*FMOD_DSP_RELEASECALLBACK)(FMOD_DSP_STATE* dsp_state);
typedef FMOD_RESULT (*FMOD_DSP_RESETCALLBACK)(FMOD_DSP_STATE* dsp_state);
typedef FMOD_RESULT (*FMOD_DSP_READCALLBACK)(FMOD_DSP_STATE* dsp_state, float* inbuffer, float* outbuffer, unsigned int length, int inchannels, int outchannels);
typedef FMOD_RESULT (*FMOD_DSP_SETPOSITIONCALLBACK)(FMOD_DSP_STATE* dsp_state, unsigned int pos);
typedef FMOD_RESULT (*FMOD_DSP_SETPARAMCALLBACK)(FMOD_DSP_STATE* dsp_state, int index, float value);
typedef FMOD_RESULT (*FMOD_DSP_GETPARAMCALLBACK)(FMOD_DSP_STATE* dsp_state, int index, float* value, char* valuestr);
typedef FMOD_RESULT (*FMOD_DSP_DIALOGCALLBACK)(FMOD_DSP_STATE* dsp_state, void* hwnd, int show);

typedef struct FMOD_DSP_DESCRIPTION {
    char name[32];
    unsigned int version;
    int channels;
    FMOD_DSP_CREATECALLBACK create;
    FMOD_DSP_RELEASECALLBACK release;
    FMOD_DSP_RESETCALLBACK reset;
    FMOD_DSP_READCALLBACK read;
    FMOD_DSP_SETPOSITIONCALLBACK setposition;
    int numparameters;
    FMOD_DSP_PARAMETERDESC* paramdesc;
    FMOD_DSP_SETPARAMCALLBACK setparameter;
    FMOD_DSP_GETPARAMCALLBACK getparameter;
    FMOD_DSP_DIALOGCALLBACK config;
    int configwidth;
    int configheight;
    void* userdata;
} FMOD_DSP_DESCRIPTION;

/* FMOD Ex C function prototypes (resolved dynamically via dlsym). */
FMOD_RESULT FMOD_System_GetVersion(FMOD_SYSTEM* system, unsigned int* version);
FMOD_RESULT FMOD_System_GetSoftwareFormat(FMOD_SYSTEM* system, int* samplerate, FMOD_SOUND_FORMAT* format, int* numoutputchannels, int* maxinputchannels, FMOD_DSP_RESAMPLER* resamplemethod, int* bits);
FMOD_RESULT FMOD_System_GetChannel(FMOD_SYSTEM* system, int channelid, FMOD_CHANNEL** channel);
FMOD_RESULT FMOD_System_LockDSP(FMOD_SYSTEM* system);
FMOD_RESULT FMOD_System_UnlockDSP(FMOD_SYSTEM* system);
FMOD_RESULT FMOD_System_CreateDSP(FMOD_SYSTEM* system, FMOD_DSP_DESCRIPTION* description, FMOD_DSP** dsp);
FMOD_RESULT FMOD_System_CreateChannelGroup(FMOD_SYSTEM* system, const char* name, FMOD_CHANNELGROUP** channelgroup);
FMOD_RESULT FMOD_Channel_IsPlaying(FMOD_CHANNEL* channel, FMOD_BOOL* isplaying);
FMOD_RESULT FMOD_Channel_IsVirtual(FMOD_CHANNEL* channel, FMOD_BOOL* isvirtual);
FMOD_RESULT FMOD_Channel_GetCurrentSound(FMOD_CHANNEL* channel, FMOD_SOUND** sound);
FMOD_RESULT FMOD_Channel_GetMode(FMOD_CHANNEL* channel, FMOD_MODE* mode);
FMOD_RESULT FMOD_Channel_Get3DAttributes(FMOD_CHANNEL* channel, FMOD_VECTOR* pos, FMOD_VECTOR* vel);
FMOD_RESULT FMOD_Channel_Get3DPanLevel(FMOD_CHANNEL* channel, float* level);
FMOD_RESULT FMOD_Channel_Set3DPanLevel(FMOD_CHANNEL* channel, float level);
FMOD_RESULT FMOD_Channel_AddDSP(FMOD_CHANNEL* channel, FMOD_DSP* dsp, FMOD_DSPCONNECTION** connection);
FMOD_RESULT FMOD_Channel_GetChannelGroup(FMOD_CHANNEL* channel, FMOD_CHANNELGROUP** channelgroup);
FMOD_RESULT FMOD_Channel_SetChannelGroup(FMOD_CHANNEL* channel, FMOD_CHANNELGROUP* channelgroup);
FMOD_RESULT FMOD_ChannelGroup_Release(FMOD_CHANNELGROUP* channelgroup);
FMOD_RESULT FMOD_ChannelGroup_AddGroup(FMOD_CHANNELGROUP* channelgroup, FMOD_CHANNELGROUP* group);
FMOD_RESULT FMOD_ChannelGroup_GetParentGroup(FMOD_CHANNELGROUP* channelgroup, FMOD_CHANNELGROUP** group);
FMOD_RESULT FMOD_ChannelGroup_AddDSP(FMOD_CHANNELGROUP* channelgroup, FMOD_DSP* dsp, FMOD_DSPCONNECTION** connection);
FMOD_RESULT FMOD_Sound_GetFormat(FMOD_SOUND* sound, FMOD_SOUND_TYPE* type, FMOD_SOUND_FORMAT* format, int* channels, int* bits);
FMOD_RESULT FMOD_DSP_Remove(FMOD_DSP* dsp);
FMOD_RESULT FMOD_DSP_Release(FMOD_DSP* dsp);
FMOD_RESULT FMOD_DSP_GetUserData(FMOD_DSP* dsp, void** userdata);
FMOD_RESULT FMOD_DSP_SetActive(FMOD_DSP* dsp, FMOD_BOOL active);

/* Steam Audio 4.8.x C API subset (resolved dynamically via dlopen/dlsym). */
#define STEAMAUDIO_VERSION_MAJOR 4
#define STEAMAUDIO_VERSION_MINOR 8
#define STEAMAUDIO_VERSION_PATCH 1
#define STEAMAUDIO_VERSION (((uint32_t)(STEAMAUDIO_VERSION_MAJOR) << 16) | \
                            ((uint32_t)(STEAMAUDIO_VERSION_MINOR) << 8) | \
                            ((uint32_t)(STEAMAUDIO_VERSION_PATCH)))

typedef int32_t IPLint32;
typedef uint32_t IPLuint32;
typedef uint8_t IPLuint8;
typedef float IPLfloat32;
typedef size_t IPLsize;

typedef enum {
    IPL_STATUS_SUCCESS = 0,
    IPL_STATUS_FAILURE,
    IPL_STATUS_OUTOFMEMORY,
    IPL_STATUS_INITIALIZATION
} IPLerror;

typedef enum {
    IPL_SIMDLEVEL_SSE2 = 0,
    IPL_SIMDLEVEL_SSE4,
    IPL_SIMDLEVEL_AVX,
    IPL_SIMDLEVEL_AVX2,
    IPL_SIMDLEVEL_AVX512
} IPLSIMDLevel;

typedef enum {
    IPL_CONTEXTFLAGS_VALIDATION = 1 << 0,
    IPL_CONTEXTFLAGS_FORCE_32BIT = 0x7fffffff
} IPLContextFlags;

typedef enum {
    IPL_HRTFTYPE_DEFAULT = 0,
    IPL_HRTFTYPE_SOFA
} IPLHRTFType;

typedef enum {
    IPL_HRTFNORMTYPE_NONE = 0,
    IPL_HRTFNORMTYPE_RMS
} IPLHRTFNormType;

typedef enum {
    IPL_HRTFINTERPOLATION_NEAREST = 0,
    IPL_HRTFINTERPOLATION_BILINEAR
} IPLHRTFInterpolation;

typedef enum {
    IPL_AUDIOEFFECTSTATE_TAILREMAINING = 0,
    IPL_AUDIOEFFECTSTATE_TAILCOMPLETE
} IPLAudioEffectState;

typedef struct _IPLContext_t* IPLContext;
typedef struct _IPLHRTF_t* IPLHRTF;
typedef struct _IPLBinauralEffect_t* IPLBinauralEffect;

typedef struct {
    IPLfloat32 x;
    IPLfloat32 y;
    IPLfloat32 z;
} IPLVector3;

typedef struct {
    IPLuint32 version;
    void (*logCallback)(int level, const char* message);
    void* (*allocateCallback)(IPLsize size, IPLsize alignment);
    void (*freeCallback)(void* memoryBlock);
    IPLSIMDLevel simdLevel;
    IPLContextFlags flags;
} IPLContextSettings;

typedef struct {
    IPLint32 samplingRate;
    IPLint32 frameSize;
} IPLAudioSettings;

typedef struct {
    IPLint32 numChannels;
    IPLint32 numSamples;
    IPLfloat32** data;
} IPLAudioBuffer;

typedef struct {
    IPLHRTFType type;
    const char* sofaFileName;
    const IPLuint8* sofaData;
    int sofaDataSize;
    float volume;
    IPLHRTFNormType normType;
} IPLHRTFSettings;

typedef struct {
    IPLHRTF hrtf;
} IPLBinauralEffectSettings;

typedef struct {
    IPLVector3 direction;
    IPLHRTFInterpolation interpolation;
    IPLfloat32 spatialBlend;
    IPLHRTF hrtf;
    IPLfloat32* peakDelays;
} IPLBinauralEffectParams;

IPLerror iplContextCreate(IPLContextSettings* settings, IPLContext* context);
void iplContextRelease(IPLContext* context);
IPLerror iplHRTFCreate(IPLContext context, IPLAudioSettings* audioSettings, IPLHRTFSettings* hrtfSettings, IPLHRTF* hrtf);
void iplHRTFRelease(IPLHRTF* hrtf);
IPLerror iplBinauralEffectCreate(IPLContext context, IPLAudioSettings* audioSettings, IPLBinauralEffectSettings* effectSettings, IPLBinauralEffect* effect);
void iplBinauralEffectRelease(IPLBinauralEffect* effect);
IPLAudioEffectState iplBinauralEffectApply(IPLBinauralEffect effect, IPLBinauralEffectParams* params, IPLAudioBuffer* in, IPLAudioBuffer* out);
void iplBinauralEffectReset(IPLBinauralEffect effect);
