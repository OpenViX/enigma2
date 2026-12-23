/*
 * RAM write buffering utilities
 * samsamsam 2018
 *
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA 02111-1307 USA
 *
 */

/* ***************************** */
/* Includes                      */
/* ***************************** */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <memory.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdbool.h>
#include <assert.h>
#include <time.h>

#include "common.h"
#include "debug.h"
#include "misc.h"
#include "writer.h"

/* ***************************** */
/* Types                         */
/* ***************************** */
typedef enum OutputType_e{
    OUTPUT_UNK,
    OUTPUT_AUDIO,
    OUTPUT_VIDEO,
} OutputType_t;

/* A node holds the iovec segments of one WriteV() call: their lengths
 * (segCount of them) behind the node, then their data. The buffering thread
 * writes them one by one, as writev() does on the decoder devices: several
 * drivers parse every write() of a PES header on its own. */
typedef struct BufferingNode_s {
    uint32_t dataSize;
    uint32_t segCount;
    OutputType_t dataType;
    void *stamp;
    struct BufferingNode_s *next;
} BufferingNode_t;

#define NODE_SEGMENTS(node) ((uint32_t *)((uint8_t *)(node) + sizeof(BufferingNode_t)))
#define NODE_DATA(node) ((uint8_t *)(node) + sizeof(BufferingNode_t) + (node)->segCount * sizeof(uint32_t))

/* ***************************** */
/* Macros/Constants              */
/* ***************************** */
#define cERR_LINUX_DVB_BUFFERING_NO_ERROR      0
#define cERR_LINUX_DVB_BUFFERING_ERROR        -1

/* ***************************** */
/* Variables                     */
/* ***************************** */
static pthread_t bufferingThread;
static pthread_mutex_t bufferingMtx;
static pthread_cond_t  bufferingExitCond;
static pthread_cond_t  bufferingDataConsumedCond;
static pthread_cond_t  bufferingWriteFinishedCond;
static pthread_cond_t  bufferingdDataAddedCond;
static bool hasBufferingThreadStarted = false;
static BufferingNode_t *bufferingQueueHead = NULL;
static BufferingNode_t *bufferingQueueTail = NULL;

static uint32_t maxBufferingDataSize = 0;
static uint32_t bufferingDataSize = 0;

static int videofd = -1;
static int audiofd = -1;
static int g_pfd[2] = {-1, -1};

/* set while the thread is in a write() to a device, not while it waits for
 * room in it: the flushes wait for the end of that write only */
static bool g_bDuringWrite = false;
static bool g_bWritingAudio = false;
static bool g_bSignalWriteFinish = false;
/* LinuxDvbBuffClose() asks the thread to end, guarded by bufferingMtx */
static bool g_bClosing = false;
/* counted up by each flush (all data / the audio), guarded by bufferingMtx:
 * a chunk taken from the queue before a flush is not written after it */
static uint32_t g_flushSerial = 0;
static uint32_t g_audioFlushSerial = 0;

static void *g_pWriteStamp = NULL;

/* the chunk the thread writes, with the flushes it was taken after */
typedef struct WriteTicket_s {
    uint32_t flushSerial;
    uint32_t audioFlushSerial;
    bool audio;
} WriteTicket_t;

/* ***************************** */
/* Prototypes                    */
/* ***************************** */
static void DropQueuedAudio(void);

/* ***************************** */
/* MISC Functions                */
/* ***************************** */
static void WriteWakeUp()
{
    int ret = write(g_pfd[1], "x", 1);
    if (ret != 1) {
        buff_printf(20, "WriteWakeUp write return %d\n", ret);
    }
}

/* The write guard of the thread (see WriteWithRetry()): the chunk is wanted
 * while no flush has come since it was taken from the queue. The flushes
 * wait only for a write() that runs (writing = 1 until ChunkWritten()), not
 * for a wait for room: in the Vu+ driver that wait cannot be ended early. */
static int ChunkWanted(void *arg, int writing)
{
    const WriteTicket_t *ticket = arg;
    int wanted;

    pthread_mutex_lock(&bufferingMtx);
    wanted = !g_bClosing && ticket->flushSerial == g_flushSerial &&
             (!ticket->audio || ticket->audioFlushSerial == g_audioFlushSerial);
    if (wanted && writing)
    {
        g_bDuringWrite = true;
        g_bWritingAudio = ticket->audio;
    }
    pthread_mutex_unlock(&bufferingMtx);
    return wanted;
}

static void ChunkWritten(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&bufferingMtx);
    g_bDuringWrite = false;
    g_bWritingAudio = false;
    if (g_bSignalWriteFinish)
    {
        pthread_cond_broadcast(&bufferingWriteFinishedCond);
        g_bSignalWriteFinish = false;
    }
    pthread_mutex_unlock(&bufferingMtx);
}

/* **************************** */
/* Worker Thread                */
/* **************************** */
static void LinuxDvbBuffThread(Context_t *context) 
{
    int flags = 0;
    static BufferingNode_t *nodePtr = NULL;
    buff_printf(20, "ENTER\n");

    if (pipe(g_pfd) == -1)
        buff_err("critical error\n");
    
    /* Make read and write ends of pipe nonblocking */
    if ((flags = fcntl(g_pfd[0], F_GETFL)) == -1)
        buff_err("critical error\n");
    
    /* Make read end nonblocking */
    flags |= O_NONBLOCK;
    if (fcntl(g_pfd[0], F_SETFL, flags) == -1)
        buff_err("critical error\n");
    
    if ((flags = fcntl(g_pfd[1], F_GETFL)) == -1)
        buff_err("critical error\n");
    
    /* Make write end nonblocking */
    flags |= O_NONBLOCK;
    if (fcntl(g_pfd[1], F_SETFL, flags) == -1)
        buff_err("critical error\n");

    PlaybackDieNowRegisterCallback(WriteWakeUp);
    
    while (0 == PlaybackDieNow(0))
    {
        pthread_mutex_lock(&bufferingMtx);
        g_bDuringWrite = false;
        g_bWritingAudio = false;
        if (g_bSignalWriteFinish)
        {
            pthread_cond_signal(&bufferingWriteFinishedCond);
            g_bSignalWriteFinish = false;
        }

        if (nodePtr)
        {
            free(nodePtr);
            nodePtr = NULL;
            /* signal that we free some space in queue */
            pthread_cond_signal(&bufferingDataConsumedCond);
        }

        if (g_bClosing)
        {
            pthread_mutex_unlock(&bufferingMtx);
            break;
        }
        
        if (!bufferingQueueHead)
        {
            assert(bufferingQueueTail == NULL);
            
            /* Queue is empty we need to wait for data to be added */
            pthread_cond_wait(&bufferingdDataAddedCond, &bufferingMtx);
            pthread_mutex_unlock(&bufferingMtx);
            continue; /* To check PlaybackDieNow(0) */
        }
        else
        {
            nodePtr = bufferingQueueHead;
            bufferingQueueHead = bufferingQueueHead->next;
            if (bufferingQueueHead == NULL)
            {
                bufferingQueueTail = NULL;
            }
            
            if (bufferingDataSize >= (nodePtr->dataSize + sizeof(BufferingNode_t)))
            {
                bufferingDataSize -= (nodePtr->dataSize + sizeof(BufferingNode_t));
            }
            else
            {
                assert(bufferingDataSize == 0);
                bufferingDataSize = 0;
            }
        }

        if (nodePtr && nodePtr->dataType == OUTPUT_VIDEO && context->playback->isSeeking &&
            context->playback->stamp == nodePtr->stamp)
        {
            /* An audio switch without a seek (live, paused, trick, DASH
             * before its clear) keeps the stamp: the video waits for its end
             * instead of being dropped. A seek changes the stamp, the node
             * is dropped then. The audio of the old track goes, as before. */
            DropQueuedAudio();
            nodePtr->next = bufferingQueueHead;
            bufferingQueueHead = nodePtr;
            if (bufferingQueueTail == NULL)
            {
                bufferingQueueTail = nodePtr;
            }
            bufferingDataSize += nodePtr->dataSize + sizeof(BufferingNode_t);
            nodePtr = NULL;
            pthread_mutex_unlock(&bufferingMtx);
            usleep(10000);
            continue;
        }

        /* The data is written without the mutex. A flush does not wait for
         * the wait for room in the device, only for a write() that runs:
         * the ticket of the chunk says whether a flush has come since it
         * was taken from the queue, and then the rest of it is dropped,
         * also when the wait for room ends after the flush (and after the
         * clear of the device that follows it). */
        if (nodePtr && !context->playback->isSeeking &&
            (nodePtr->dataType == OUTPUT_VIDEO || !context->playback->isAudioSwitching) &&
            context->playback->stamp == nodePtr->stamp)
        {
            /* Write data to valid output, segment by segment */
            uint8_t *dataPtr = NODE_DATA(nodePtr);
            const uint32_t *segments = NODE_SEGMENTS(nodePtr);
            uint32_t seg;
            int fd = nodePtr->dataType == OUTPUT_VIDEO ? videofd : audiofd;
            WriteTicket_t ticket = {g_flushSerial, g_audioFlushSerial, nodePtr->dataType == OUTPUT_AUDIO};
            const WriteGuard_t guard = {ChunkWanted, ChunkWritten, &ticket};
            pthread_mutex_unlock(&bufferingMtx);
            for (seg = 0; seg < nodePtr->segCount; seg++)
            {
                if (segments[seg] && 0 != WriteWithRetry(context, g_pfd[0], fd, &guard, dataPtr,
                                                         segments[seg], nodePtr->dataType == OUTPUT_VIDEO))
                {
                    buff_err("Something is WRONG\n");
                    break;
                }
                if (!ChunkWanted(&ticket, 0))
                {
                    break;
                }
                dataPtr += segments[seg];
            }
        }
        else
        {
            pthread_mutex_unlock(&bufferingMtx);
        }
    }
    
    pthread_mutex_lock(&bufferingMtx);
    /* the node written last is freed by the next turn of the loop only */
    free(nodePtr);
    nodePtr = NULL;
    /* no write is running any more: release a flush that waits for its end */
    g_bDuringWrite = false;
    g_bWritingAudio = false;
    g_bSignalWriteFinish = false;
    pthread_cond_broadcast(&bufferingWriteFinishedCond);
    /* the close looks at the flag as soon as it is woken, and the thread
     * of the next open makes a pipe of its own: both before the signal */
    close(g_pfd[0]);
    close(g_pfd[1]);
    g_pfd[0] = -1;
    g_pfd[1] = -1;
    hasBufferingThreadStarted = false;
    pthread_cond_signal(&bufferingExitCond);
    pthread_mutex_unlock(&bufferingMtx);
    
    buff_printf(20, "EXIT\n");
}

int32_t LinuxDvbBuffSetSize(const uint32_t bufferSize)
{
    maxBufferingDataSize = bufferSize;
    return cERR_LINUX_DVB_BUFFERING_NO_ERROR;
}

uint32_t LinuxDvbBuffGetSize()
{
    return maxBufferingDataSize;
}

int32_t LinuxDvbBuffOpen(Context_t *context, char *type, int outfd, void *mtx)
{
    int32_t error = 0;
    int32_t ret = cERR_LINUX_DVB_BUFFERING_NO_ERROR;
    
    buff_printf(10, "\n");

    if (!hasBufferingThreadStarted) 
    {
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

        (void)mtx;
        g_bClosing = false;

        /* init synchronization prymitives, the thread uses them at once */
        pthread_mutex_init(&bufferingMtx, NULL);

        pthread_cond_init(&bufferingExitCond, NULL);
        pthread_cond_init(&bufferingDataConsumedCond, NULL);
        pthread_cond_init(&bufferingWriteFinishedCond, NULL);
        pthread_cond_init(&bufferingdDataAddedCond, NULL);

        /* set before the thread runs: it clears the flag when it ends */
        hasBufferingThreadStarted = true;
        if((error = Ext3ThreadCreate(&bufferingThread, &attr, (void *)&LinuxDvbBuffThread, context)) != 0) 
        {
            buff_printf(10, "Creating thread, error:%d:%s\n", error, strerror(error));

            hasBufferingThreadStarted = false;
            ret = cERR_LINUX_DVB_BUFFERING_ERROR;
        }
        else 
        {
            buff_printf(10, "Created thread\n");
        }
    }
    
    if (!ret)
    {
        if (!strcmp("video", type) && -1 == videofd)
        {
            videofd = outfd;
        }
        else if (!strcmp("audio", type) && -1 == audiofd)
        {
            audiofd = outfd;
        }
        else
        {
            ret = cERR_LINUX_DVB_BUFFERING_ERROR;
        }
    }

    buff_printf(10, "exiting with value %d\n", ret);
    return ret;
}

int32_t LinuxDvbBuffClose(Context_t *context)
{
    int32_t ret = 0;
    
    buff_printf(10, "\n");
    videofd = -1;
    audiofd = -1;
    
    if (hasBufferingThreadStarted) 
    {
        struct timespec max_wait = {0, 0};
        
        /* WakeUp if we are waiting in the write */ 
        WriteWakeUp();
        
        pthread_mutex_lock(&bufferingMtx);
        /* the thread leaves its loop also when PlaybackDieNow is not set */
        g_bClosing = true;
        /* wake up if thread is waiting for data */ 
        pthread_cond_signal(&bufferingdDataAddedCond);
        
        /* wait for thread end */
#if 0
        /* This code causes symbol versioning of clock_gettime@GLIBC_2.17 */
        clock_gettime(CLOCK_REALTIME, &max_wait);
        max_wait.tv_sec += 1;
#else
        max_wait.tv_sec = time(NULL) + 2;
#endif
        /* the thread clears the flag under the lock before it signals */
        while (hasBufferingThreadStarted &&
               0 == pthread_cond_timedwait(&bufferingExitCond, &bufferingMtx, &max_wait));
        pthread_mutex_unlock(&bufferingMtx);

        if (!hasBufferingThreadStarted)
        {
            /* destroy synchronization prymitives?
             * for a moment, we'll exit linux process, 
             * so the system will do this for us
             */
            /*
            pthread_mutex_destroy(&bufferingMtx);
            pthread_cond_destroy(&bufferingDataConsumedCond);
            pthread_cond_destroy(&bufferingWriteFinishedCond);
            pthread_cond_destroy(&bufferingdDataAddedCond);
            */
        }
    }
    
    ret = hasBufferingThreadStarted ? cERR_LINUX_DVB_BUFFERING_ERROR : cERR_LINUX_DVB_BUFFERING_NO_ERROR;

    buff_printf(10, "exiting with value %d\n", ret);
    return ret;
}

int32_t LinuxDvbBuffFlush(Context_t *context)
{
    static BufferingNode_t *nodePtr = NULL;
    buff_printf(40, "ENTER bufferingQueueHead[%p]\n", bufferingQueueHead);
    
    /* signal if we are waiting for write to DVB decoders */
    WriteWakeUp();

    pthread_mutex_lock(&bufferingMtx);
    while (bufferingQueueHead)
    {
       nodePtr = bufferingQueueHead;
       bufferingQueueHead = nodePtr->next;
       bufferingDataSize -= (nodePtr->dataSize + sizeof(BufferingNode_t));
       free(nodePtr);
    }
    bufferingQueueHead = NULL;
    bufferingQueueTail = NULL;
    buff_printf(40, "bufferingDataSize [%u]\n", bufferingDataSize);
    assert(bufferingDataSize == 0);
    bufferingDataSize = 0;

    /* signal that queue is empty */
    pthread_cond_signal(&bufferingDataConsumedCond);

    /* the chunk the thread holds is not written after this, see ChunkWanted() */
    g_flushSerial++;
    while (g_bDuringWrite && !PlaybackDieNow(0))
    {
        g_bSignalWriteFinish = true;
        pthread_cond_wait(&bufferingWriteFinishedCond, &bufferingMtx);
    }

    pthread_mutex_unlock(&bufferingMtx);
    buff_printf(40, "EXIT\n");
    
    return 0;
}

int32_t LinuxDvbBuffResume(Context_t *context)
{
    /* signal if we are waiting for write to DVB decoders 
     * 
     */
    WriteWakeUp();
    
    return 0;
}

int32_t LinuxDvbBuffFlushAudio(Context_t *context)
{
    WriteWakeUp();
    pthread_mutex_lock(&bufferingMtx);
    DropQueuedAudio();
    g_audioFlushSerial++;
    while (g_bWritingAudio && !PlaybackDieNow(0))
    {
        g_bSignalWriteFinish = true;
        pthread_cond_wait(&bufferingWriteFinishedCond, &bufferingMtx);
    }
    pthread_mutex_unlock(&bufferingMtx);
    return 0;
}

/* The queued audio chunks are freed, the video stays; bufferingMtx is held. */
static void DropQueuedAudio(void)
{
    BufferingNode_t **link;
    bufferingQueueTail = NULL;
    for (link = &bufferingQueueHead; *link; )
    {
        BufferingNode_t *node = *link;
        if (node->dataType == OUTPUT_AUDIO)
        {
            *link = node->next;
            bufferingDataSize -= node->dataSize + sizeof(*node);
            free(node);
        }
        else
        {
            bufferingQueueTail = node;
            link = &node->next;
        }
    }
    pthread_cond_signal(&bufferingDataConsumedCond);
}

void LinuxDvbBuffSetStamp(void *stamp)
{
    g_pWriteStamp = stamp;
}

ssize_t BufferingWriteV(int fd, const struct iovec *iov, int ic) 
{
    OutputType_t dataType = OUTPUT_UNK;
    BufferingNode_t *nodePtr = NULL;
    uint8_t *dataPtr = NULL;
    uint32_t chunkSize = 0;
    uint32_t i = 0;
    bool queued = false;
    
    buff_printf(60, "ENTER\n");
    if (fd < 0)
    {
        /* a device whose open has failed: the buffering keeps -1 for a
         * device it was not given, the chunk would be queued for that one */
        buff_err("output device not open\n");
        errno = EBADF;
        return cERR_LINUX_DVB_BUFFERING_ERROR;
    }
    if (fd == videofd)
    {
        buff_printf(60, "VIDEO\n");
        dataType = OUTPUT_VIDEO;
    }
    else if (fd == audiofd)
    {
        buff_printf(60, "AUDIO\n");
        dataType = OUTPUT_AUDIO;
    }
    else if (PlaybackDieNow(0))
    {
        /* the stop has closed the buffering before the play thread ended
         * (see LinuxDvbStop()): the chunk is dropped, as below */
        for (i = 0; i < ic; ++i)
        {
            chunkSize += iov[i].iov_len;
        }
        return chunkSize;
    }
    else
    {
        buff_err("Unknown output type\n");
        return cERR_LINUX_DVB_BUFFERING_ERROR;
    }

    for (i=0; i<ic; ++i)
    {
        chunkSize += iov[i].iov_len;
    }
    chunkSize += sizeof(BufferingNode_t);
    
    /* Allocate memory for queue node + data */
    nodePtr = malloc(chunkSize + ic * sizeof(uint32_t));
    if (!nodePtr)
    {
        buff_err("OUT OF MEM\n");
        return cERR_LINUX_DVB_BUFFERING_ERROR;
    }
    nodePtr->segCount = ic;
    
    /* Copy data to new buffer */
    dataPtr = NODE_DATA(nodePtr);
    for (i=0; i<ic; ++i)
    {
        NODE_SEGMENTS(nodePtr)[i] = iov[i].iov_len;
        memcpy(dataPtr, iov[i].iov_base, iov[i].iov_len);
        dataPtr += iov[i].iov_len;
    }

    pthread_mutex_lock(&bufferingMtx);
    while (0 == PlaybackDieNow(0))
    {
        /* a chunk larger than the whole buffer is taken when the queue is empty */
        if (bufferingQueueHead != NULL && bufferingDataSize + chunkSize >= maxBufferingDataSize)
        {
            /* Buffering queue is full we need wait for space*/
            pthread_cond_wait(&bufferingDataConsumedCond, &bufferingMtx);
        }
        else
        {
            /* Add chunk to buffering queue */
            if (bufferingQueueHead == NULL)
            {
                bufferingQueueHead = nodePtr;
                bufferingQueueTail = nodePtr;
            }
            else
            {
                bufferingQueueTail->next = nodePtr;
                bufferingQueueTail = nodePtr;
            }
            
            bufferingDataSize += chunkSize;
            chunkSize -= sizeof(BufferingNode_t);
            nodePtr->dataSize = chunkSize;
            nodePtr->dataType = dataType;
            nodePtr->stamp = g_pWriteStamp;
            nodePtr->next = NULL;
            
            /* signal that we added some data to queue */
            pthread_cond_signal(&bufferingdDataAddedCond);
            queued = true;
            break;
        }
    }
    pthread_mutex_unlock(&bufferingMtx);
    if (!queued)
    {
        /* the playback is terminated: the chunk is dropped */
        free(nodePtr);
        chunkSize -= sizeof(BufferingNode_t);
    }
    buff_printf(60, "EXIT\n");
    return chunkSize;
}
