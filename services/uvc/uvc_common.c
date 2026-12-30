// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright (C) 2026 Guangzhou Anyka Microelectronics Co., Ltd.
 *
 * This file is part of Celestia/application/services/uvc.
 *
 * UVC common: V4L2 device open/close, buffer setup, and event loop.
 */
#define LOG_TAG "UVC_COMMON"

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "uvc_common.h"
#include "log.h"
#define log_info_app log_info
#define log_warn_app log_warn



#define PRINT(fmt, ...) printf("[UVC_DEV] " fmt, ##__VA_ARGS__)

#define CLEAR(x)  memset(&(x), 0, sizeof(x))
#define max(a, b) (((a) > (b)) ? (a) : (b))

//#define clamp(val, min, max)                                                   \
//    ({                                                                         \
//        typeof(val) __val = (val);                                             \
//        typeof(min) __min = (min);                                             \
//        typeof(max) __max = (max);                                             \
//        (void)(&__val == &__min);                                              \
//        (void)(&__val == &__max);                                              \
//        __val = __val < __min ? __min : __val;                                 \
//        __val > __max ? __max : __val;                                         \
//    })
    
#define clamp(val, min, max) ({                    \
        unsigned int __val = (val);                         \
        unsigned int __min = (min);                         \
        unsigned int __max = (max);                         \
        __val = __val < __min ? __min : __val;              \
        __val > __max ? __max : __val;                      \
    })

#define ARRAY_SIZE(a) ((sizeof(a) / sizeof(a[0])))
#define PIXFMTSTR(x)                                                           \
    (x) & 0xff, ((x) >> 8) & 0xff, ((x) >> 16) & 0xff, ((x) >> 24) & 0xff

#define NO_YUYV_FORMAT 1

/*
 * The UVC webcam gadget kernel driver (g_webcam.ko) supports changing
 * the Brightness attribute of the Processing Unit (PU). by default. If
 * the underlying video capture device supports changing the Brightness
 * attribute of the image being acquired (like the Virtual Video, VIVI
 * driver), then we should route this UVC request to the respective
 * video capture device.
 *
 * Incase, there is no actual video capture device associated with the
 * UVC gadget and we wish to use this application as the final
 * destination of the UVC specific requests then we should return
 * pre-cooked (static) responses to GET_CUR(BRIGHTNESS) and
 * SET_CUR(BRIGHTNESS) commands to keep command verifier test tools like
 * UVC class specific test suite of USBCV, happy.
 *
 * Note that the values taken below are in sync with the VIVI driver and
 * must be changed for your specific video capture device. These values
 * also work well in case there in no actual video capture device.
 */
#define PU_BRIGHTNESS_MIN_VAL     0
#define PU_BRIGHTNESS_MAX_VAL     255
#define PU_BRIGHTNESS_STEP_SIZE   1
#define PU_BRIGHTNESS_DEFAULT_VAL 127

/* Buffer representing one video frame */
struct buffer {
    struct v4l2_buffer buf;
    void* start;
    size_t length;
};

/* ---------------------------------------------------------------------------
 * UVC specific stuff
 */
struct uvc_frame_info {
    unsigned int width;
    unsigned int height;
    unsigned int intervals[8];
};

struct uvc_format_info {
    unsigned int fcc;
    struct uvc_frame_info* frames;
};

#define UVC_FRAME_INFO4(width, height, interval1, interval2) \
    {(width), (height), {(interval1), (interval2)}}

static const struct uvc_frame_info uvc_frames_yuyv[] = {
    {
        640,
        360,
        { 333333, 0 },
    },
    {
        1280,
        720,
        { 500000, 0 },
    },
    {
        0,
        0,
        {
            0,
        },
    },
};

/*#if CAMERA_OG01A1X
static struct uvc_frame_info uvc_frames_mjpeg[] = {
    UVC_FRAME_INFO4(320,240,333333,0),
    UVC_FRAME_INFO4(480,320,333333,0),
    UVC_FRAME_INFO4(640,480,333333,0),
    UVC_FRAME_INFO4(800,480,333333,0),
    UVC_FRAME_INFO4(1280,720,333333,0),
    UVC_FRAME_INFO4(1280,1024,333333,0),
    UVC_FRAME_INFO4(0,0,0,0)
};
#else*/
static struct uvc_frame_info uvc_frames_mjpeg[] = {
//    UVC_FRAME_INFO4(320,240,333333,0),
//    UVC_FRAME_INFO4(480,320,333333,0),
//    UVC_FRAME_INFO4(640,480,333333,0),
//    UVC_FRAME_INFO4(800,480,333333,0),
    UVC_FRAME_INFO4(1280,960,333333,0),
    UVC_FRAME_INFO4(1920,1080,333333,0),
    /* Terminator required: frame-count loops walk until width==0. */
    UVC_FRAME_INFO4(0,0,0,0)

    //UVC_FRAME_INFO4(3840,2880,333333,0),
  //  UVC_FRAME_INFO4(2560,1440,333333,0),
};
static struct uvc_frame_info uvc_frames_h264[] = {
    /* Single frame entry: frames[0] is overwritten with the live encode
     * params by uvc_video_config_encode_param(). Keeping exactly one entry
     * matches the single frame uvc.sh advertises in configfs. */
    UVC_FRAME_INFO4(2080,1536,333333,0),
    UVC_FRAME_INFO4(0,0,0,0)
};
static struct uvc_frame_info uvc_frames_h265[] = {
//    UVC_FRAME_INFO4(320,240,333333,0),
//    UVC_FRAME_INFO4(480,320,333333,0),
//    UVC_FRAME_INFO4(640,480,333333,0),
//    UVC_FRAME_INFO4(800,480,333333,0),
//    UVC_FRAME_INFO4(1280,720,333333,0),
//    UVC_FRAME_INFO4(1920,1080,333333,0),
//    UVC_FRAME_INFO4(2560,1440,333333,0),
    UVC_FRAME_INFO4(2080,1536,333333,0),
    UVC_FRAME_INFO4(0,0,0,0)
};

//#endif

static struct uvc_format_info uvc_formats[] = {
#ifndef NO_YUYV_FORMAT
    { V4L2_PIX_FMT_YUYV, uvc_frames_yuyv },
#endif
    { V4L2_PIX_FMT_MJPEG, uvc_frames_mjpeg }
    //{ V4L2_PIX_FMT_H264, uvc_frames_h264 }
    //{ V4L2_PIX_FMT_HEVC, uvc_frames_h265 }
};

/* ---------------------------------------------------------------------------
 *  UVC device instances
 */

/* forward declarations */
static int uvc_video_stream(struct uvc_device* dev, int enable);

/* ---------------------------------------------------------------------------
 * UVC generic stuff
 */

/* One format and one resolution only for now. */
int uvc_video_config_encode_param(fw_video_enc_param *pvenc)
{
	if(pvenc->code_type == UVC_CODEC_TYPE_H264)
	{
		uvc_formats[0].fcc = V4L2_PIX_FMT_H264;
		uvc_formats[0].frames = uvc_frames_h264;
		printf("%s_%d codetype=h264 w=%d,h=%d \n", __FUNCTION__, __LINE__, pvenc->width, pvenc->height);
	}
	else if(pvenc->code_type == UVC_CODEC_TYPE_H265)
	{
		uvc_formats[0].fcc = V4L2_PIX_FMT_HEVC;
		uvc_formats[0].frames = uvc_frames_h265;
		printf("%s_%d codetype=h265 w=%d,h=%d \n", __FUNCTION__, __LINE__, pvenc->width, pvenc->height);
	}
	else /* Default to MJPEG. */
	{
        uvc_formats[0].fcc = V4L2_PIX_FMT_MJPEG;
		uvc_formats[0].frames = uvc_frames_mjpeg;
		printf("%s_%d codetype=mjpeg w=%d,h=%d \n", __FUNCTION__, __LINE__, pvenc->width, pvenc->height);
	}
	uvc_formats[0].frames[0].width = pvenc->width;
	uvc_formats[0].frames[0].height = pvenc->height;
	if (pvenc->framerate > 0)
		/* Match the frame interval uvc.sh advertised in configfs (UVC unit
		 * is 100ns): keeps probe/commit answers consistent for non-30fps
		 * streams (e.g. uvc_photo 3840x2880@10). */
		uvc_formats[0].frames[0].intervals[0] = 10000000 / pvenc->framerate;
	
	return 0;
}

static int uvc_video_set_format(struct uvc_device *dev)
{
    struct v4l2_format fmt;
    int ret;

    CLEAR(fmt);

    fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    fmt.fmt.pix.width = dev->width;
    fmt.fmt.pix.height = dev->height;
    fmt.fmt.pix.pixelformat = dev->fcc;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    //fmt.fmt.pix.sizeimage = dev->width*dev->height;//264ok jpg not ok
    fmt.fmt.pix.sizeimage = dev->width*dev->height/2;
    if(V4L2_PIX_FMT_YUYV == fmt.fmt.pix.pixelformat){
        fmt.fmt.pix.sizeimage = dev->width*dev->height*2;
    }

    ret = ioctl(dev->uvc_fd, VIDIOC_S_FMT, &fmt);
    if (ret < 0) {
        PRINT("UVC: Unable to set format %s (%d).\n", strerror(errno), errno);
        return ret;
    }

    PRINT("UVC: Setting format to: %c%c%c%c %ux%u\n",
            (dev->fcc) & 0xff,
            ((dev->fcc)>>8) & 0xff,
            ((dev->fcc)>>16) & 0xff,
            ((dev->fcc)>>24) & 0xff,
            dev->width, dev->height);

    return 0;
}


static int uvc_video_stream(struct uvc_device* dev, int enable)
{
    int type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    int ret;

    if (!enable) {
        ret = ioctl(dev->uvc_fd, VIDIOC_STREAMOFF, &type);
        if (ret < 0) {
            PRINT("UVC: VIDIOC_STREAMOFF failed: %s (%d).\n", strerror(errno),
                errno);
            return ret;
        }

        PRINT("UVC: Stopping video stream.\n");

        return 0;
    }

    ret = ioctl(dev->uvc_fd, VIDIOC_STREAMON, &type);
    if (ret < 0) {
        PRINT("UVC: Unable to start streaming %s (%d).\n", strerror(errno),
            errno);
        return ret;
    }
    PRINT("%s --> ioctl to VIDIOC_STREAMON\n", __func__);

    PRINT("UVC: Starting video stream.\n");

    dev->uvc_shutdown_requested = 0;

    return 0;
}

static int uvc_uninit_device(struct uvc_device* dev)
{
    unsigned int i;
    int ret;

    switch (dev->io) {
        case IO_METHOD_MMAP:
            for (i = 0; i < dev->nbufs; ++i) {
                ret = munmap(dev->mem[i].start, dev->mem[i].length);
                if (ret < 0) {
                    PRINT("UVC: munmap failed\n");
                    return ret;
                }
            }

            free(dev->mem);
            break;
        default:
            if (dev->run_standalone) {
                for (i = 0; i < dev->nbufs; ++i)
                    free(dev->dummy_buf[i].start);

                free(dev->dummy_buf);
            }
            break;
    }

    return 0;
}

/* Full gadget teardown back to the pre-STREAMON state.
 *
 * Must run whenever streaming ends, INCLUDING the host-reset path: when the
 * host aborts (endpoint reset, -ECONNRESET) the gadget only reports
 * uvc_function_disable() and DQBUF/QBUF start failing WITHOUT any
 * UVC_EVENT_STREAMOFF. Leaving the mmap buffers around then makes every
 * later VIDIOC_REQBUFS fail with EBUSY and the camera never recovers.
 *
 * Called from the event thread (STREAMOFF) and the payload thread (DQBUF/QBUF
 * failure); mutex + is_streaming gate keep the uninit single-shot (munmap/free
 * are not idempotent). */
static pthread_mutex_t uvc_disable_mutex = PTHREAD_MUTEX_INITIALIZER;

static int uvc_video_reqbufs(struct uvc_device* dev, int nbufs);

static void uvc_video_disable(struct uvc_device* dev)
{
    pthread_mutex_lock(&uvc_disable_mutex);
    if (!dev->is_streaming) {
        pthread_mutex_unlock(&uvc_disable_mutex);
        return;
    }
    uvc_video_stream(dev, 0);
    uvc_uninit_device(dev);
    dev->mem = NULL;
    uvc_video_reqbufs(dev, 0);
    dev->is_streaming        = 0;
    dev->first_buffer_queued = 0;
    pthread_mutex_unlock(&uvc_disable_mutex);
}

int uvc_open(struct uvc_device** uvc, char* devname)
{
    struct uvc_device* dev;
    struct v4l2_capability cap;
    int fd;
    int ret = -EINVAL;

    fd = open(devname, O_RDWR | O_NONBLOCK);
    if (fd == -1) {
        PRINT("UVC: device open %s failed: %s (%d).\n",
                devname, strerror(errno), errno);
        return ret;
    }

    ret = ioctl(fd, VIDIOC_QUERYCAP, &cap);
    if (ret < 0) {
        PRINT("UVC: unable to query uvc device: %s (%d)\n", strerror(errno),
            errno);
        goto err;
    }

    if (!(cap.capabilities & V4L2_CAP_VIDEO_OUTPUT)) {
        PRINT("UVC: %s is no video output device\n", devname);
        goto err;
    }

    dev = calloc(1, sizeof *dev);
    if (dev == NULL) {
        ret = -ENOMEM;
        goto err;
    }

    PRINT("uvc device %s is %s on bus %s, fd is %d\n",
            devname, cap.card, cap.bus_info, fd);

    dev->uvc_fd = fd;
    *uvc        = dev;

    return 0;

err:
    close(fd);
    return ret;
}

void uvc_close_dev(struct uvc_device* dev)
{
    if (dev == NULL)
        return;
    close(dev->uvc_fd);
    free(dev);
}

/* ---------------------------------------------------------------------------
 * UVC streaming related
 */

int uvc_video_process(struct uvc_device* dev,
        unsigned char *data,unsigned int len)
{
    struct v4l2_buffer ubuf;
    struct v4l2_buffer vbuf;
    unsigned int i;
    int ret;
    /*
     * Return immediately if UVC video output device has not started
     * streaming yet.
     */
    if (!dev->is_streaming)
        return 0;
    /* Prepare a v4l2 buffer to be dequeued from UVC domain. */
    /*
    if(dev->video_empty_stream(dev->user_dev)){
        return 0;
    }*/
    CLEAR(ubuf);

    ubuf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    switch (dev->io) {
        case IO_METHOD_MMAP:
            ubuf.memory = V4L2_MEMORY_MMAP;
            break;

        case IO_METHOD_USERPTR:
        default:
            ubuf.memory = V4L2_MEMORY_USERPTR;
            break;
    }
    if (dev->run_standalone) {
        /* UVC stanalone setup. */
        ret = ioctl(dev->uvc_fd, VIDIOC_DQBUF, &ubuf);
        if (ret < 0) {
            PRINT("VIDIOC_DQBUF failed index=%d\n", ubuf.index);
            /* Host likely reset the interface (no STREAMOFF event is
             * delivered on that path) — tear down so REQBUFS recovers. */
            uvc_video_disable(dev);
            return ret;
        }
        if(len>dev->mem[ubuf.index].length)
        {
            /* Frame larger than the gadget buffer (e.g. a big 8MP MJPEG
             * frame landing in a small V4L2 buffer): memcpy would overflow
             * the heap. Drop the frame and requeue the buffer instead. */
            PRINT("uvc: drop frame len=%u > buffer len=%u, requeue idx=%d\n",
                    len,dev->mem[ubuf.index].length,ubuf.index);
            dev->dqbuf_count++;
            ret = ioctl(dev->uvc_fd, VIDIOC_QBUF, &ubuf);
            if (ret < 0) {
                PRINT("VIDIOC_QBUF failed index=%d\n", ubuf.index);
                uvc_video_disable(dev);
                return ret;
            }
            dev->qbuf_count++;
            return 0;
        }
        //ubuf.bytesused = dev->video_fill_stream(
        //dev->user_dev,dev->mem[ubuf.index].start,ubuf.index);
        ubuf.bytesused = len;
        memcpy(dev->mem[ubuf.index].start,data,len);
        dev->dqbuf_count++;
        ret = ioctl(dev->uvc_fd, VIDIOC_QBUF, &ubuf);
        if (ret < 0) {
            PRINT("VIDIOC_QBUF failed index=%d\n", ubuf.index);
            /* Gadget got disabled underneath us (host abort): same
             * recovery as DQBUF above. */
            uvc_video_disable(dev);
            return ret;
        }

        dev->qbuf_count++;
    } else {
        PRINT("dev->run_standalone=%d\n", dev->run_standalone);
    }

    return 0;
}

static int uvc_video_qbuf_mmap(struct uvc_device* dev)
{
    unsigned int i;
    int ret;

    for (i = 0; i < dev->nbufs; ++i) {
        PRINT("%s --> i=%u, start=%p, buf=%p\n",
                __func__, i, dev->mem[i].start, &dev->mem[i].buf);
        memset(&dev->mem[i].buf, 0, sizeof(dev->mem[i].buf));

        dev->mem[i].buf.type   = V4L2_BUF_TYPE_VIDEO_OUTPUT;
        dev->mem[i].buf.memory = V4L2_MEMORY_MMAP;
        dev->mem[i].buf.index  = i;
        dev->mem[i].buf.bytesused = 0;

        /* UVC standalone setup. */
        if (dev->run_standalone) {
          //dev->mem[i].buf.bytesused = dev->video_fill_stream(
          //dev->user_dev,dev->mem[i].start,i);
        }

        ret = ioctl(dev->uvc_fd, VIDIOC_QBUF, &(dev->mem[i].buf));
        if (ret < 0) {
            PRINT(
                "UVC: VIDIOC_QBUF failed : %s (%d).\n", strerror(errno), errno);
            return ret;
        }
        PRINT("%s --> ioctl VIDIOC_QBUF\n", __func__);

        dev->qbuf_count++;
    }

    return 0;
}

static int uvc_video_qbuf_userptr(struct uvc_device* dev)
{
    unsigned int i;
    int ret;

    /* UVC standalone setup. */
    if (dev->run_standalone) {
        for (i = 0; i < dev->nbufs; ++i) {
            struct v4l2_buffer buf;

            CLEAR(buf);
            buf.type      = V4L2_BUF_TYPE_VIDEO_OUTPUT;
            buf.memory    = V4L2_MEMORY_USERPTR;
            buf.m.userptr = (unsigned long)dev->dummy_buf[i].start;
            buf.length    = dev->dummy_buf[i].length;
            buf.index     = i;

            ret = ioctl(dev->uvc_fd, VIDIOC_QBUF, &buf);
            if (ret < 0) {
                PRINT("UVC: VIDIOC_QBUF failed : %s (%d).\n", strerror(errno),
                    errno);
                return ret;
            }

            dev->qbuf_count++;
        }
    }

    return 0;
}

static int uvc_video_qbuf(struct uvc_device* dev)
{
    int ret = 0;

    switch (dev->io) {
        case IO_METHOD_MMAP:
            PRINT("%s --> uvc_video_qbuf_mmap\n", __func__);
            ret = uvc_video_qbuf_mmap(dev);
            break;

        case IO_METHOD_USERPTR:
            ret = uvc_video_qbuf_userptr(dev);
            break;

        default:
            ret = -EINVAL;
            break;
    }

    return ret;
}

static int uvc_video_reqbufs_mmap(struct uvc_device* dev, int nbufs)
{
    struct v4l2_requestbuffers rb;
    unsigned int i;
    int ret;

    CLEAR(rb);

    rb.count  = nbufs;
    rb.type   = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    rb.memory = V4L2_MEMORY_MMAP;

    ret = ioctl(dev->uvc_fd, VIDIOC_REQBUFS, &rb);
    if (ret < 0) {
        if (ret == -EINVAL)
            PRINT("UVC: does not support memory mapping\n");
        else
            PRINT("UVC: Unable to allocate buffers: %s (%d).\n",
                strerror(errno), errno);
        goto err;
    }

    if (!rb.count)
        return 0;

    if (rb.count < 2) {
        PRINT("UVC: Insufficient buffer memory.\n");
        ret = -EINVAL;
        goto err;
    }

    /* Map the buffers. */
    dev->mem = calloc(rb.count, sizeof dev->mem[0]);
    if (!dev->mem) {
        PRINT("UVC: Out of memory\n");
        ret = -ENOMEM;
        goto err;
    }

    for (i = 0; i < rb.count; ++i) {
        memset(&dev->mem[i].buf, 0, sizeof(dev->mem[i].buf));

        dev->mem[i].buf.type   = V4L2_BUF_TYPE_VIDEO_OUTPUT;
        dev->mem[i].buf.memory = V4L2_MEMORY_MMAP;
        dev->mem[i].buf.index  = i;

        ret = ioctl(dev->uvc_fd, VIDIOC_QUERYBUF, &(dev->mem[i].buf));
        if (ret < 0) {
            PRINT("UVC: VIDIOC_QUERYBUF failed for buf %u: "
                  "%s (%d).\n",
                i, strerror(errno), errno);
            ret = -EINVAL;
            goto err_free;
        }
        dev->mem[i].start = mmap(NULL /* start anywhere */,
            dev->mem[i].buf.length, PROT_READ | PROT_WRITE /* required */,
            MAP_SHARED /* recommended */, dev->uvc_fd,
            dev->mem[i].buf.m.offset);

        if (MAP_FAILED == dev->mem[i].start) {
            PRINT("UVC: Unable to map buffer %u: %s (%d).\n", i,
                strerror(errno), errno);
            dev->mem[i].length = 0;
            ret                = -EINVAL;
            goto err_free;
        }

        dev->mem[i].length = dev->mem[i].buf.length;
        PRINT("UVC: Buffer %u mapped at address %p, length=%d.\n", i,
            dev->mem[i].start, dev->mem[i].length);
    }

    dev->nbufs = rb.count;
    PRINT("UVC: %s --> %u buffers allocated-1.\n", __func__, rb.count);

    return 0;

err_free:
    free(dev->mem);
err:
    return ret;
}

static int uvc_video_reqbufs_userptr(struct uvc_device* dev, int nbufs)
{
    struct v4l2_requestbuffers rb;
    unsigned int i, j, bpl, payload_size;
    int ret;

    CLEAR(rb);

    rb.count  = nbufs;
    rb.type   = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    rb.memory = V4L2_MEMORY_USERPTR;

    ret = ioctl(dev->uvc_fd, VIDIOC_REQBUFS, &rb);
    if (ret < 0) {
        if (ret == -EINVAL)
            PRINT("UVC: does not support user pointer i/o\n");
        else
            PRINT(
                "UVC: VIDIOC_REQBUFS error %s (%d).\n", strerror(errno), errno);
        goto err;
    }

    if (!rb.count)
        return 0;

    dev->nbufs = rb.count;
    PRINT("UVC: %s --> %u buffers allocated-2.\n", __func__, rb.count);

    if (dev->run_standalone) {
        /* Allocate buffers to hold dummy data pattern. */
        dev->dummy_buf = calloc(rb.count, sizeof dev->dummy_buf[0]);
        if (!dev->dummy_buf) {
            PRINT("UVC: Out of memory\n");
            ret = -ENOMEM;
            goto err;
        }

        switch (dev->fcc) {
            case V4L2_PIX_FMT_YUYV:
                bpl          = dev->width * 2;
                payload_size = dev->width * dev->height * 2;
                break;
            case V4L2_PIX_FMT_MJPEG:
                /* Compressed estimate (matches dwMaxVideoFrameSize); the
                 * missing break used to fall through and double the size. */
                payload_size = dev->width * dev->height / 3;
                break;
            case V4L2_PIX_FMT_H264:
            case V4L2_PIX_FMT_HEVC:
                payload_size = dev->width * dev->height;
                break;
        }

        for (i = 0; i < rb.count; ++i) {
            dev->dummy_buf[i].length = payload_size;
            dev->dummy_buf[i].start  = malloc(payload_size);
            if (!dev->dummy_buf[i].start) {
                PRINT("UVC: Out of memory\n");
                ret = -ENOMEM;
                goto err;
            }
#if 0
            if (V4L2_PIX_FMT_YUYV == dev->fcc)
                for (j = 0; j < dev->height; ++j)
                    memset(
                        dev->dummy_buf[i].start + j * bpl, dev->color++, bpl);

            if (V4L2_PIX_FMT_MJPEG == dev->fcc)
                memcpy(dev->dummy_buf[i].start, dev->imgdata, dev->imgsize);
#endif
        }

        dev->mem = dev->dummy_buf;
    }

    return 0;

err:
    return ret;
}

static int uvc_video_reqbufs(struct uvc_device* dev, int nbufs)
{
    int ret = 0;

    switch (dev->io) {
        case IO_METHOD_MMAP:
            ret = uvc_video_reqbufs_mmap(dev, nbufs);
            break;

        case IO_METHOD_USERPTR:
            ret = uvc_video_reqbufs_userptr(dev, nbufs);
            break;

        default:
            ret = -EINVAL;
            break;
    }

    return ret;
}

/*
 * This function is called in response to either:
 * 	- A SET_ALT(interface 1, alt setting 1) command from USB host,
 * 	  if the UVC gadget supports an ISOCHRONOUS video streaming endpoint
 * 	  or,
 *
 *	- A UVC_VS_COMMIT_CONTROL command from USB host, if the UVC gadget
 *	  supports a BULK type video streaming endpoint.
 */
static int uvc_handle_streamon_event(struct uvc_device* dev)
{
    int ret;
    uvc_video_set_format(dev);
    PRINT("%s --> uvc_video_reqbufs\n", __func__);
    ret = uvc_video_reqbufs(dev, dev->nbufs);
    if (ret < 0)
        goto err;
    PRINT("%s run_standalone=%d\n", __func__, dev->run_standalone);
    /* Common setup. */

    /* Queue buffers to UVC domain and start streaming. */
    PRINT("%s --> uvc_video_qbuf\n", __func__);
    ret = uvc_video_qbuf(dev);
    if (ret < 0)
        goto err;

    if (dev->run_standalone) {
        PRINT("%s --> uvc_video_stream\n", __func__);
        uvc_video_stream(dev, 1);
        dev->first_buffer_queued = 1;
        dev->is_streaming        = 1;
    }

    return 0;

err:
    return ret;
}

/* ---------------------------------------------------------------------------
 * UVC Request processing
 */

static void uvc_fill_streaming_control(struct uvc_device* dev,
    struct uvc_streaming_control* ctrl, int iframe, int iformat)
{
    const struct uvc_format_info* format;
    const struct uvc_frame_info* frame;
    unsigned int nframes;

    if (iformat < 0)
        iformat = ARRAY_SIZE(uvc_formats) + iformat;
    if (iformat < 0 || iformat >= (int)ARRAY_SIZE(uvc_formats))
        return;
    format = &uvc_formats[iformat];

    nframes = 0;
    while (format->frames[nframes].width != 0)
        ++nframes;

    if (iframe < 0)
        iframe = nframes + iframe;
    if (iframe < 0 || iframe >= (int)nframes)
        return;
    frame = &format->frames[iframe];

    memset(ctrl, 0, sizeof *ctrl);

    ctrl->bmHint          = 1;
    ctrl->bFormatIndex    = iformat + 1;
    ctrl->bFrameIndex     = iframe + 1;
    ctrl->dwFrameInterval = frame->intervals[0];
    switch (format->fcc) {
        case V4L2_PIX_FMT_YUYV:
            ctrl->dwMaxVideoFrameSize = frame->width * frame->height * 2;
            break;
        case V4L2_PIX_FMT_MJPEG:
            /* Compressed size, not raw w*h: at 3840x2880 the raw value (11MB)
             * makes conservative hosts refuse the alt setting. w*h/4 (2.75MB
             * @8MP) covers the real q75 frame (~1.5-1.8MB) with headroom. */
            ctrl->dwMaxVideoFrameSize =  frame->width * frame->height / 3;
            break;
        case V4L2_PIX_FMT_H264:
        case V4L2_PIX_FMT_HEVC:
            ctrl->dwMaxVideoFrameSize = dev->width * dev->height;
    }
    char *fcc = (char *)&format->fcc;
    PRINT("format->fcc %c%c%c%c dwMaxVideoFrameSize %d, width %d height %d\n",
    fcc[0],fcc[1],fcc[2],fcc[3], ctrl->dwMaxVideoFrameSize, frame->width, frame->height);
    /* TODO: the UVC maxpayload transfer size should be filled
     * by the driver.
     */
    if (!dev->bulk)
        ctrl->dwMaxPayloadTransferSize
            = (dev->maxpkt) * (dev->mult + 1) * (dev->burst + 1);
    else
        ctrl->dwMaxPayloadTransferSize = ctrl->dwMaxVideoFrameSize;
    ctrl->bmFramingInfo    = 3;
    ctrl->bPreferedVersion = 1;
    ctrl->bMaxVersion      = 1;

}

static void uvc_events_process_standard(struct uvc_device* dev,
    struct usb_ctrlrequest* ctrl, struct uvc_request_data* resp)
{
    PRINT("standard request\n");
    (void)dev;
    (void)ctrl;
    (void)resp;
}

static void uvc_events_process_control(struct uvc_device* dev, uint8_t req,
    uint8_t cs, uint8_t entity_id, uint8_t len, struct uvc_request_data* resp)
{
    switch (entity_id) {
        case 0:
            switch (cs) {
                case UVC_VC_REQUEST_ERROR_CODE_CONTROL:
                    /* Send the request error code last prepared. */
                    resp->data[0] = dev->request_error_code.data[0];
                    resp->length  = dev->request_error_code.length;
                    break;

                default:
                    /*
                     * If we were not supposed to handle this
                     * 'cs', prepare an error code response.
                     */
                    dev->request_error_code.data[0] = 0x06;
                    dev->request_error_code.length  = 1;
                    break;
            }
            break;

        /* Camera terminal unit 'UVC_VC_INPUT_TERMINAL'. */
        case 1:
            switch (cs) {
                /*
                 * We support only 'UVC_CT_AE_MODE_CONTROL' for CAMERA
                 * terminal, as our bmControls[0] = 2 for CT. Also we
                 * support only auto exposure.
                 */
                case UVC_CT_AE_MODE_CONTROL:
                    switch (req) {
                        case UVC_SET_CUR:
                            /* Incase of auto exposure, attempts to
                             * programmatically set the auto-adjusted
                             * controls are ignored.
                             */
                            resp->data[0] = 0x01;
                            resp->length  = 1;
                            /*
                             * For every successfully handled control
                             * request set the request error code to no
                             * error.
                             */
                            dev->request_error_code.data[0] = 0x00;
                            dev->request_error_code.length  = 1;
                            break;

                        case UVC_GET_INFO:
                            /*
                             * TODO: We support Set and Get requests, but
                             * don't support async updates on an video
                             * status (interrupt) endpoint as of
                             * now.
                             */
                            resp->data[0] = 0x03;
                            resp->length  = 1;
                            /*
                             * For every successfully handled control
                             * request set the request error code to no
                             * error.
                             */
                            dev->request_error_code.data[0] = 0x00;
                            dev->request_error_code.length  = 1;
                            break;

                        case UVC_GET_CUR:
                        case UVC_GET_DEF:
                        case UVC_GET_RES:
                            /* Auto Mode auto Exposure Time, auto Iris. */
                            resp->data[0] = 0x02;
                            resp->length  = 1;
                            /*
                             * For every successfully handled control
                             * request set the request error code to no
                             * error.
                             */
                            dev->request_error_code.data[0] = 0x00;
                            dev->request_error_code.length  = 1;
                            break;
                        default:
                            /*
                             * We don't support this control, so STALL the
                             * control ep.
                             */
                            resp->length = -EL2HLT;
                            /*
                             * For every unsupported control request
                             * set the request error code to appropriate
                             * value.
                             */
                            dev->request_error_code.data[0] = 0x07;
                            dev->request_error_code.length  = 1;
                            break;
                    }
                    break;

                default:
                    /*
                     * We don't support this control, so STALL the control
                     * ep.
                     */
                    resp->length = -EL2HLT;
                    /*
                     * If we were not supposed to handle this
                     * 'cs', prepare a Request Error Code response.
                     */
                    dev->request_error_code.data[0] = 0x06;
                    dev->request_error_code.length  = 1;
                    break;
            }
            break;

        /* processing unit 'UVC_VC_PROCESSING_UNIT' */
        case 2:
            switch (cs) {
                /*
                 * We support only 'UVC_PU_BRIGHTNESS_CONTROL' for Processing
                 * Unit, as our bmControls[0] = 1 for PU.
                 */
                case UVC_PU_BRIGHTNESS_CONTROL:
                    switch (req) {
                        case UVC_SET_CUR:
                            resp->data[0] = 0x0;
                            resp->length  = len;
                            /*
                             * For every successfully handled control
                             * request set the request error code to no
                             * error
                             */
                            dev->request_error_code.data[0] = 0x00;
                            dev->request_error_code.length  = 1;
                            break;
                        case UVC_GET_MIN:
                            resp->data[0] = PU_BRIGHTNESS_MIN_VAL;
                            resp->length  = 2;
                            /*
                             * For every successfully handled control
                             * request set the request error code to no
                             * error
                             */
                            dev->request_error_code.data[0] = 0x00;
                            dev->request_error_code.length  = 1;
                            break;
                        case UVC_GET_MAX:
                            resp->data[0] = PU_BRIGHTNESS_MAX_VAL;
                            resp->length  = 2;
                            /*
                             * For every successfully handled control
                             * request set the request error code to no
                             * error
                             */
                            dev->request_error_code.data[0] = 0x00;
                            dev->request_error_code.length  = 1;
                            break;
                        case UVC_GET_CUR:
                            resp->length = 2;
                            memcpy(&resp->data[0], &dev->brightness_val,
                                resp->length);
                            /*
                             * For every successfully handled control
                             * request set the request error code to no
                             * error
                             */
                            dev->request_error_code.data[0] = 0x00;
                            dev->request_error_code.length  = 1;
                            break;
                        case UVC_GET_INFO:
                            /*
                             * We support Set and Get requests and don't
                             * support async updates on an interrupt endpt
                             */
                            resp->data[0] = 0x03;
                            resp->length  = 1;
                            /*
                             * For every successfully handled control
                             * request, set the request error code to no
                             * error.
                             */
                            dev->request_error_code.data[0] = 0x00;
                            dev->request_error_code.length  = 1;
                            break;
                        case UVC_GET_DEF:
                            resp->data[0] = PU_BRIGHTNESS_DEFAULT_VAL;
                            resp->length  = 2;
                            /*
                             * For every successfully handled control
                             * request, set the request error code to no
                             * error.
                             */
                            dev->request_error_code.data[0] = 0x00;
                            dev->request_error_code.length  = 1;
                            break;
                        case UVC_GET_RES:
                            resp->data[0] = PU_BRIGHTNESS_STEP_SIZE;
                            resp->length  = 2;
                            /*
                             * For every successfully handled control
                             * request, set the request error code to no
                             * error.
                             */
                            dev->request_error_code.data[0] = 0x00;
                            dev->request_error_code.length  = 1;
                            break;
                        default:
                            /*
                             * We don't support this control, so STALL the
                             * default control ep.
                             */
                            resp->length = -EL2HLT;
                            /*
                             * For every unsupported control request
                             * set the request error code to appropriate
                             * code.
                             */
                            dev->request_error_code.data[0] = 0x07;
                            dev->request_error_code.length  = 1;
                            break;
                    }
                    break;

                default:
                    /*
                     * We don't support this control, so STALL the control
                     * ep.
                     */
                    resp->length = -EL2HLT;
                    /*
                     * If we were not supposed to handle this
                     * 'cs', prepare a Request Error Code response.
                     */
                    dev->request_error_code.data[0] = 0x06;
                    dev->request_error_code.length  = 1;
                    break;
            }

            break;

        default:
            /*
             * If we were not supposed to handle this
             * 'cs', prepare a Request Error Code response.
             */
            dev->request_error_code.data[0] = 0x06;
            dev->request_error_code.length  = 1;
            break;
    }

    PRINT("%s:%d control request (req 0x%02x cs 0x%02x entity_id 0x%02x resp length "
          "%d)\n", __FUNCTION__, __LINE__,
        req, cs, entity_id, resp->length);
}/*end of func*/

static void uvc_events_process_streaming(struct uvc_device* dev, uint8_t req,
    uint8_t cs, struct uvc_request_data* resp)
{
    struct uvc_streaming_control* ctrl;

    PRINT("streaming request (req %02x cs %02x)\n", req, cs);

    if (cs != UVC_VS_PROBE_CONTROL && cs != UVC_VS_COMMIT_CONTROL)
        return;

    ctrl         = (struct uvc_streaming_control*)&resp->data;
    resp->length = sizeof *ctrl;

    switch (req) {
        case UVC_SET_CUR:
            dev->control = cs;
            resp->length = 34;
            break;

        case UVC_GET_CUR:
            if (cs == UVC_VS_PROBE_CONTROL)
                memcpy(ctrl, &dev->probe, sizeof *ctrl);
            else
                memcpy(ctrl, &dev->commit, sizeof *ctrl);
            //PRINT("GET CUR, ctrl->dwMaxVideoFrameSize=%d\n",
            //        ctrl->dwMaxVideoFrameSize);
            break;

        case UVC_GET_MIN:
        case UVC_GET_MAX:
        case UVC_GET_DEF:
            uvc_fill_streaming_control(dev, ctrl, req == UVC_GET_MAX ? -1 : 0,
                req == UVC_GET_MAX ? -1 : 0);
            break;

        case UVC_GET_RES:
            CLEAR(ctrl);
            break;

        case UVC_GET_LEN:
            resp->data[0] = 0x00;
            resp->data[1] = 0x22;
            resp->length  = 2;
            break;

        case UVC_GET_INFO:
            resp->data[0] = 0x03;
            resp->length  = 1;
            break;
    }
    if (req != UVC_SET_CUR)
        PRINT("streaming request "
                "(bFormatIndex=%d,bFrameIndex=%d,"
                "dwMaxVideoFrameSize=%d,dwMaxPayloadTransferSize=%d)\n",
                ctrl->bFormatIndex,ctrl->bFrameIndex,
                ctrl->dwMaxVideoFrameSize, ctrl->dwMaxPayloadTransferSize);
}

static void uvc_events_process_class(struct uvc_device* dev,
    struct usb_ctrlrequest* ctrl, struct uvc_request_data* resp)
{
    if ((ctrl->bRequestType & USB_RECIP_MASK) != USB_RECIP_INTERFACE)
        return;

    switch (ctrl->wIndex & 0xff) {
        case UVC_INTF_CONTROL1:
            uvc_events_process_control(dev, ctrl->bRequest, ctrl->wValue >> 8,
                ctrl->wIndex >> 8, ctrl->wLength, resp);
            break;

        case UVC_INTF_STREAMING1:
            uvc_events_process_streaming(
                dev, ctrl->bRequest, ctrl->wValue >> 8, resp);
            break;

        case UVC_INTF_CONTROL2:
            uvc_events_process_control(dev, ctrl->bRequest, ctrl->wValue >> 8,
                ctrl->wIndex >> 8, ctrl->wLength, resp);
            break;

        case UVC_INTF_STREAMING2:
            uvc_events_process_streaming(
                dev, ctrl->bRequest, ctrl->wValue >> 8, resp);
            break;

        default:
            break;
    }
}

static void uvc_events_process_setup(struct uvc_device* dev,
    struct usb_ctrlrequest* ctrl, struct uvc_request_data* resp)
{
    dev->control = 0;

#ifdef ENABLE_USB_REQUEST_DEBUG
    PRINT("%s bRequestType %02x bRequest %02x wValue %04x wIndex %04x "
          "wLength %04x\n", __func__,
        ctrl->bRequestType, ctrl->bRequest, ctrl->wValue, ctrl->wIndex,
        ctrl->wLength);
#endif
    switch (ctrl->bRequestType & USB_TYPE_MASK) {
        case USB_TYPE_STANDARD:
            uvc_events_process_standard(dev, ctrl, resp);
            break;

        case USB_TYPE_CLASS:
            uvc_events_process_class(dev, ctrl, resp);
            break;

        default:
            break;
    }
}

static int uvc_events_process_control_data(struct uvc_device* dev, uint8_t cs,
    uint8_t entity_id, struct uvc_request_data* data)
{
    switch (entity_id) {
        /* Processing unit 'UVC_VC_PROCESSING_UNIT'. */
        case 2:
            switch (cs) {
                /*
                 * We support only 'UVC_PU_BRIGHTNESS_CONTROL' for Processing
                 * Unit, as our bmControls[0] = 1 for PU.
                 */
                case UVC_PU_BRIGHTNESS_CONTROL:
                #if USE_V4L2
                    memcpy(&dev->brightness_val, data->data, data->length);
                    /* UVC - V4L2 integrated path. */
                    if (!dev->run_standalone)
                        /*
                         * Try to change the Brightness attribute on
                         * Video capture device. Note that this try may
                         * succeed or end up with some error on the
                         * video capture side. By default to keep tools
                         * like USBCV's UVC test suite happy, we are
                         * maintaining a local copy of the current
                         * brightness value in 'dev->brightness_val'
                         * variable and we return the same value to the
                         * Host on receiving a GET_CUR(BRIGHTNESS)
                         * control request.
                         *
                         * FIXME: Keeping in view the point discussed
                         * above, notice that we ignore the return value
                         * from the function call below. To be strictly
                         * compliant, we should return the same value
                         * accordingly.
                         */
                        v4l2_set_ctrl(dev->vdev, dev->brightness_val,
                            V4L2_CID_BRIGHTNESS);
                #endif
                    break;

                default:
                    break;
            }

            break;

        default:
            break;
    }

    PRINT("Control Request data phase (cs %02x entity %02x)\n", cs, entity_id);

    return 0;
}

static int uvc_events_process_data(
    struct uvc_device* dev, struct uvc_request_data* data)
{
    struct uvc_streaming_control* target;
    struct uvc_streaming_control* ctrl;
    // struct v4l2_format fmt;
    const struct uvc_format_info* format;
    const struct uvc_frame_info* frame;
    const unsigned int* interval;
    unsigned int iformat, iframe;
    unsigned int nframes;
    unsigned int* val = (unsigned int*)data->data;
    int ret;

    switch (dev->control) {
        case UVC_VS_PROBE_CONTROL:
            PRINT("setting probe control, length = %d\n", data->length);
            target = &dev->probe;
            break;

        case UVC_VS_COMMIT_CONTROL:
            PRINT("setting commit control, length = %d\n", data->length);
            target = &dev->commit;
            break;

        default:
            PRINT("setting unknown control, length = %d\n", data->length);

            /*
             * As we support only BRIGHTNESS control, this request is
             * for setting BRIGHTNESS control.
             * Check for any invalid SET_CUR(BRIGHTNESS) requests
             * from Host. Note that we support Brightness levels
             * from 0x0 to 0x10 in a step of 0x1. So, any request
             * with value greater than 0x10 is invalid.
             */
            if (*val > PU_BRIGHTNESS_MAX_VAL) {
                return -EINVAL;
            } else {
                ret = uvc_events_process_control_data(
                    dev, UVC_PU_BRIGHTNESS_CONTROL, 2, data);
                if (ret < 0)
                    goto err;

                return 0;
            }
    }

    ctrl    = (struct uvc_streaming_control*)&data->data;
    PRINT("bFormatIndex %d, bFrameIndex %d, "
            "dwMaxVideoFrameSize %d, dwMaxPayloadTransferSize %d\n",
            ctrl->bFormatIndex, ctrl->bFrameIndex,
            ctrl->dwMaxVideoFrameSize, ctrl->dwMaxPayloadTransferSize);
    iformat = clamp((unsigned int)ctrl->bFormatIndex, 1U,
        (unsigned int)ARRAY_SIZE(uvc_formats));
    format  = &uvc_formats[iformat - 1];

    nframes = 0;
    while (format->frames[nframes].width != 0)
        ++nframes;

    iframe   = clamp((unsigned int)ctrl->bFrameIndex, 1U, nframes);
    frame    = &format->frames[iframe - 1];
    interval = frame->intervals;

    while (interval[0] < ctrl->dwFrameInterval && interval[1])
        ++interval;

    /* Save host-requested resolution. */
    target->bFormatIndex = iformat;
    target->bFrameIndex  = iframe;
    switch (format->fcc) {
        case V4L2_PIX_FMT_YUYV:
            target->dwMaxVideoFrameSize = frame->width * frame->height * 2;
            break;
        case V4L2_PIX_FMT_MJPEG:
            /* Compressed size estimate, must match fill_streaming_control. */
            target->dwMaxVideoFrameSize = frame->width * frame->height / 3;
            if (dev->bulk) {
                target->dwMaxPayloadTransferSize = target->dwMaxVideoFrameSize;
            }
            break;
        case V4L2_PIX_FMT_H264:
        case V4L2_PIX_FMT_HEVC:
            target->dwMaxVideoFrameSize = frame->width * frame->height;
            if (dev->bulk) {
                target->dwMaxPayloadTransferSize = target->dwMaxVideoFrameSize;
            }
            break;
    }
    target->dwFrameInterval = *interval;
    log_warn_app("width:%d, height:%d, iframe:%d, fcc:%d", frame->width, frame->height, iframe, format->fcc);

    if (dev->control == UVC_VS_COMMIT_CONTROL) {
        dev->fcc    = format->fcc;
        dev->width  = frame->width;
        dev->height = frame->height;
        if (dev->bulk) {
            PRINT("%s --> uvc_handle_streamon_event\n", __func__);
            uvc_handle_streamon_event(dev);
        }
    }
    if (dev->control == UVC_VS_PROBE_CONTROL) {
        PRINT("format->fcc = %c%c%c%c,frame->width = %u,frame->height = %u\n",
                format->fcc & 0xff,
                (format->fcc >> 8) & 0xff,
                (format->fcc >> 16) & 0xff,
                (format->fcc >> 24) & 0xff,
                frame->width,frame->height);
    }
    if (dev->control == UVC_VS_COMMIT_CONTROL) {
        PRINT("dev->fcc = %c%c%c%c,dev->width = %u,dev->height = %u\n",
                dev->fcc & 0xff,
                (dev->fcc >> 8) & 0xff,
                (dev->fcc >> 16) & 0xff,
                (dev->fcc >> 24) & 0xff,
                dev->width,dev->height);
    }

    log_warn_app("dev width:%d, height:%d", dev->width, dev->height);
    return 0;
err:
    return ret;
}/* end of func */

__u32 uvc_events_process(struct uvc_device* dev)
{
    struct v4l2_event v4l2_event;
    struct uvc_event* uvc_event = (void*)&v4l2_event.u.data;
    struct uvc_request_data resp;
    int ret;
    PRINT("%s uvc_fd %d\n", __func__, dev->uvc_fd);
    ret = ioctl(dev->uvc_fd, VIDIOC_DQEVENT, &v4l2_event);
    if (ret != 0) {
        PRINT("VIDIOC_DQEVENT failed: %s (%d)\n", strerror(errno), errno);
        return 0;
    }

    memset(&resp, 0, sizeof resp);
    resp.length = -EL2HLT;

    switch (v4l2_event.type) {
        case UVC_EVENT_CONNECT:
            PRINT("UVC_EVENT_CONNECT\n");
            break;

        case UVC_EVENT_DISCONNECT:
            dev->uvc_shutdown_requested = 1;
            PRINT("UVC_EVENT_DISCONNECT\n");
            break;

        case UVC_EVENT_SETUP:
            //PRINT("UVC_EVENT_SETUP\n");
            uvc_events_process_setup(dev, &uvc_event->req, &resp);
            goto send_res;

        case UVC_EVENT_DATA:
            PRINT("UVC_EVENT_DATA\n");
            ret = uvc_events_process_data(dev, &uvc_event->data);
            if (ret < 0){
                goto send_res;
            }
            if (dev->bulk && (dev->control == UVC_VS_COMMIT_CONTROL)) {
                return UVC_EVENT_STREAMON;
            }
            break;

        case UVC_EVENT_STREAMON:
            if (!dev->bulk) {
                PRINT("%s --> UVC_EVENT_STREAMON\n", __func__);
                uvc_handle_streamon_event(dev);
            }
            break;

        case UVC_EVENT_STREAMOFF:
            /* ... and now UVC streaming.. */
            PRINT("%s --> UVC_EVENT_STREAMOFF\n", __func__);
            uvc_video_disable(dev);
            break;
    }
    return v4l2_event.type;
send_res:

    ret = ioctl(dev->uvc_fd, UVCIOC_SEND_RESPONSE, &resp);
    if (ret < 0) {
        PRINT("UVCIOC_S_EVENT failed: %s (%d)\n", strerror(errno), errno);
        return 0;
    }
    return  v4l2_event.type;
}

void uvc_events_init(struct uvc_device* dev, int sensor_mode)
{
    log_info_app("uvc events in");
    struct v4l2_event_subscription sub;
    int i, j;

    uvc_fill_streaming_control(dev, &dev->probe, 0, 0);
    uvc_fill_streaming_control(dev, &dev->commit, 0, 0);

    if (dev->bulk) {
        /* FIXME Crude hack, must be negotiated with the driver. */
        dev->probe.dwMaxPayloadTransferSize
            = dev->commit.dwMaxPayloadTransferSize = dev->width * dev->height;
    }

    memset(&sub, 0, sizeof sub);
    sub.type = UVC_EVENT_SETUP;
    ioctl(dev->uvc_fd, VIDIOC_SUBSCRIBE_EVENT, &sub);
    sub.type = UVC_EVENT_DATA;
    ioctl(dev->uvc_fd, VIDIOC_SUBSCRIBE_EVENT, &sub);
    sub.type = UVC_EVENT_STREAMON;
    ioctl(dev->uvc_fd, VIDIOC_SUBSCRIBE_EVENT, &sub);
    sub.type = UVC_EVENT_STREAMOFF;
    ioctl(dev->uvc_fd, VIDIOC_SUBSCRIBE_EVENT, &sub);
    if (dev->bulk) {
        sub.type = UVC_EVENT_CONNECT;
        ioctl(dev->uvc_fd, VIDIOC_SUBSCRIBE_EVENT, &sub);
        sub.type = UVC_EVENT_DISCONNECT;
        ioctl(dev->uvc_fd, VIDIOC_SUBSCRIBE_EVENT, &sub);
    }

    for (i = 0; i < ARRAY_SIZE(uvc_formats); i++) {
        struct uvc_format_info* format;
        format = &uvc_formats[i];
        j = 0;
        while (format->frames[j].width != 0) {
            if (sensor_mode == 2) { /* Vertical stitch dual sensor. */
                format->frames[j].height *= 2;
            }
#if WEBCAM_ROTATE
            unsigned int k;
            k = format->frames[j].width;
            format->frames[j].width = format->frames[j].height;
            format->frames[j].height = k;
#endif
            j++;
        }
    }
    log_info_app("start uvc");
	//printf("%s_%d start t=%lld \n", __FUNCTION__, __LINE__, get_sys_run_time64());
}

