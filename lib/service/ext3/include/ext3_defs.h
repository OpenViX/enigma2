/* the defines config.h gave exteplayer3 (configure.ac of exteplayer3), force included in every source of the module */
#ifndef __EXT3_DEFS_H__
#define __EXT3_DEFS_H__
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#ifndef _LARGEFILE64_SOURCE
#define _LARGEFILE64_SOURCE 1
#endif
#ifndef _LARGEFILE_SOURCE
#define _LARGEFILE_SOURCE 1
#endif
/* linux/dvb/audio.h has AUDIO_GET_PTS up to Linux 4.17 only */
#define AUDIO_GET_PTS _IOR('o', 19, __u64)

/* every thread of the module is made through here, so that a playback that cannot be ended can be cut down thread by
 * thread (Ext3PlayerKillThreads in ext3_main.c): the standalone player had the end of its process for that */
/* no system header here: this file is included before every source, and a header that comes first decides the feature
 * macros (_XOPEN_SOURCE of lpcm.c) for it. The types are void *: pthread_t * and pthread_attr_t * go in as they are. */
int Ext3ThreadCreate(void *thread, const void *attr, void *(*fn)(void *), void *arg);
/* a line with the time, for the steps of a stop (what takes long shows in the log of enigma2) */
void Ext3StopLog(const char *what);
#endif
