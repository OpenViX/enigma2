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
#endif
