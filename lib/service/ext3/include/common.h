#ifndef COMMON_H_
#define COMMON_H_

#include<stdint.h>

#include "container.h"
#include "output.h"
#include "manager.h"
#include "playback.h"
#include <pthread.h>

typedef struct PlayFiles_t 
{ 
    char *szFirstFile;
    char *szSecondFile;
    char *szFirstMoovAtomFile;
    char *szSecondMoovAtomFile;
    uint64_t iFirstFileSize;
    uint64_t iSecondFileSize;
    uint64_t iFirstMoovAtomOffset;
    uint64_t iSecondMoovAtomOffset;
} PlayFiles_t;

typedef struct Context_s 
{
    PlaybackHandler_t	*playback;
    ContainerHandler_t	*container;
    OutputHandler_t		*output;
    ManagerHandler_t	*manager;
} Context_t;

int container_ffmpeg_update_tracks(Context_t *context, char *filename, int initial);
int32_t container_ffmpeg_get_hdr_type(void);
/* The HDR10 metadata of the container (mastering display, content light level) as one prefix SEI NAL unit in Annex B
 * form, for the HEVC writer to send with the parameter sets. len 0: none. */
void WriterH265SetHdrSei(const uint8_t *nal, unsigned int len);

const char* GetGraphicSubPath();
int32_t GetGraphicWindowWidth();
int32_t GetGraphicWindowHeight();

void E2iSendMsg(const char * format, ...) __attribute__((format(printf, 1, 2)));
void E2iStartMsg(void);
void E2iEndMsg(void);

#endif
