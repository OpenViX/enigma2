/* TrueHD and DTS passthrough on HiSilicon receivers through /dev/hi_ao, see
 * output/hisi_ao.c. */
#ifndef HISI_AO_H_
#define HISI_AO_H_

#include "writer.h"

#define HISI_AO_TRUEHD "A_HIAO/TRUEHD"
#define HISI_AO_DTS    "A_HIAO/DTS"

/* 1 on a HiSilicon receiver set to passthrough whose vendor libraries load */
int HisiAoAvailable(void);

/* gives the audio track back, for a track played by the DVB device; no-op when
 * none is held */
void HisiAoRelease(void);

/* in linuxdvb_mipsel.c: the clock of the video decoder, 0 on success */
int LinuxDvbVideoPts(unsigned long long *pts);

extern Writer_t WriterAudioHisiAoTrueHD;
extern Writer_t WriterAudioHisiAoDTS;

#endif
