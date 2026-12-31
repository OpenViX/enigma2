#ifndef HISI_AVPLAY_H_
#define HISI_AVPLAY_H_

#include "output.h"

/* Output through HI_UNF_AVPLAY of the HiSilicon SDK instead of the DVB
 * devices (output/hisi_avplay.c). Off unless --hisi-avplay is given. */
extern Output_t HisiAvPlayOutput;

/* --hisi-avplay; the module is loaded anew for every playback */
void HisiAvPlayRequest(int on);

/* --pip N: picture in picture, video only, placed by /proc/stb/vmpeg/N */
void HisiAvPlayPipSet(int decoder);

/* 1: requested and usable here (HiSilicon, no passthrough, libraries there).
 * All audio is then decoded to PCM. */
int HisiAvPlayWanted(void);

/* 1: the video of this encoding can be fed to AVPLAY */
int HisiAvPlayTakesVideo(const char *encoding);

#endif
