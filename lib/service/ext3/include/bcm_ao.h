/* TrueHD passthrough on Broadcom receivers, see
 * output/bcm_ao.c. */
#ifndef BCM_AO_H_
#define BCM_AO_H_

#include "writer.h"

#define BCM_AO_TRUEHD "A_BCMAO/TRUEHD"

/* 1 on a receiver set to passthrough that has one of the two outputs for it */
int BcmAoAvailable(void);

/* takes the audio decoder from the DVB audio device, to be called before that
 * one is started. What is written without it is dropped */
void BcmAoPrepare(void);

/* gives the audio decoder back; no-op when it is not held */
void BcmAoRelease(void);

/* 1 while it is held */
int BcmAoRunning(void);

/* silence while the playback is paused */
void BcmAoPause(int pause);

/* in linuxdvb_mipsel.c: the clock of the video decoder, 0 on success */
int LinuxDvbVideoPts(unsigned long long *pts);

extern Writer_t WriterAudioBcmAoTrueHD;

#endif
