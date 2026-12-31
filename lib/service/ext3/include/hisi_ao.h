/* TrueHD passthrough, and the Dolby Digital (Plus) transcoded from it, on
 * HiSilicon receivers through /dev/hi_ao, see output/hisi_ao.c. */
#ifndef HISI_AO_H_
#define HISI_AO_H_

#include "writer.h"

#define HISI_AO_TRUEHD "A_HIAO/TRUEHD"
/* what the transcoder of the player encodes, see manager/audio.c */
#define HISI_AO_AC3    "A_HIAO/AC3"
#define HISI_AO_EAC3   "A_HIAO/EAC3"

/* 1 on a HiSilicon receiver set to passthrough whose vendor libraries load */
int HisiAoAvailable(void);

/* takes the audio track, to be called before the DVB audio decoder is started;
 * without it the output thread takes it at the first data */
void HisiAoPrepare(void);

/* gives the audio track back, for a track played by the DVB device; no-op when
 * none is held */
void HisiAoRelease(void);

/* the master track on its own, for output/hisi_avplay.c: 1 on success.
 * Destroying it gives the role back to the track which had it */
int HisiAoMasterCreate(uint32_t *track);
void HisiAoMasterDestroy(uint32_t track);

/* in linuxdvb_mipsel.c: the clock of the video decoder, 0 on success */
int LinuxDvbVideoPts(unsigned long long *pts);

/* in linuxdvb_mipsel.c: stops (1) or starts again (0) the DVB audio decoder,
 * 0 on success */
int LinuxDvbAudioHold(int hold);

extern Writer_t WriterAudioHisiAoTrueHD;
extern Writer_t WriterAudioHisiAoAC3;
extern Writer_t WriterAudioHisiAoEAC3;

#endif
