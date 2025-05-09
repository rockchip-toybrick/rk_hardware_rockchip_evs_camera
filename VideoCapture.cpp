/*
 * Copyright (C) 2016 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#include <stdio.h>
#include <stdlib.h>
#include <error.h>
#include <errno.h>
#include <iomanip>
#include <memory.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <poll.h>

#include <android-base/logging.h>

#include "assert.h"

#include "VideoCapture.h"


// NOTE:  This developmental code does not properly clean up resources in case of failure
//        during the resource setup phase.  Of particular note is the potential to leak
//        the file descriptor.  This must be fixed before using this code for anything but
//        experimentation.
bool VideoCapture::open(const char* deviceName, const int32_t width, const int32_t height) {
    // If we want a polling interface for getting frames, we would use O_NONBLOCK
//    int mDeviceFd = open(deviceName, O_RDWR | O_NONBLOCK, 0);
    mDeviceFd = ::open(deviceName, O_RDWR | O_NONBLOCK | O_CLOEXEC, 0);
    if (mDeviceFd < 0) {
        PLOG(ERROR) << "failed to open device " << deviceName;
        return false;
    }

    v4l2_capability caps;
    {
        int result = ioctl(mDeviceFd, VIDIOC_QUERYCAP, &caps);
        if (result  < 0) {
            PLOG(ERROR) << "failed to get device caps for " << deviceName;
            return false;
        }
    }

    // Report device properties
    LOG(DEBUG) << "Open Device: " << deviceName << " (fd = " << mDeviceFd << ")";
    LOG(DEBUG) << "  Driver: " << caps.driver;
    LOG(DEBUG) << "  Card: " << caps.card;
    LOG(DEBUG) << "  Version: " << ((caps.version >> 16) & 0xFF)
                               << "." << ((caps.version >> 8) & 0xFF)
                               << "." << (caps.version & 0xFF);
    LOG(DEBUG) << "  All Caps: " << std::hex << std::setw(8) << caps.capabilities;
    LOG(DEBUG) << "  Dev Caps: " << std::hex << caps.device_caps;

    // Verify we can use this device for video capture
    if ((!(caps.capabilities & V4L2_CAP_VIDEO_CAPTURE_MPLANE) &&
        !(caps.capabilities & V4L2_CAP_VIDEO_CAPTURE)) ||
        !(caps.capabilities & V4L2_CAP_STREAMING)) {
        // Can't do streaming capture.
        LOG(ERROR) << "Streaming capture not supported by " << deviceName;
        return false;
    }

    if (caps.capabilities & V4L2_CAP_VIDEO_CAPTURE_MPLANE)
        mBuftype = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    else if (caps.capabilities & V4L2_CAP_VIDEO_CAPTURE)
        mBuftype = V4L2_BUF_TYPE_VIDEO_CAPTURE;

    mMemtype = RK_QNX_VIRT ? V4L2_MEMORY_USERPTR : V4L2_MEMORY_MMAP;

    // Set our desired output format
    v4l2_format format;
    format.type = mBuftype;

    format.fmt.pix.pixelformat = RK_QNX_VIRT ? V4L2_PIX_FMT_ARGB32 : V4L2_PIX_FMT_YUYV;
    format.fmt.pix.width = width;
    format.fmt.pix.height = height;
    LOG(INFO) << "Requesting format: "
              << ((char*)&format.fmt.pix.pixelformat)[0]
              << ((char*)&format.fmt.pix.pixelformat)[1]
              << ((char*)&format.fmt.pix.pixelformat)[2]
              << ((char*)&format.fmt.pix.pixelformat)[3]
              << "(" << std::hex << std::setw(8) << format.fmt.pix.pixelformat << ")";

    if (ioctl(mDeviceFd, VIDIOC_S_FMT, &format) < 0) {
        PLOG(ERROR) << "VIDIOC_S_FMT failed";
    }

    mFormat = format.fmt.pix.pixelformat;
    mWidth  = format.fmt.pix.width;
    mHeight = format.fmt.pix.height;
    mStride = format.fmt.pix.bytesperline;

    // Make sure we're initialized to the STOPPED state
    mRunMode = STOPPED;
    mFrames.clear();

    // Ready to go!
    return true;
}


void VideoCapture::close() {
    LOG(DEBUG) << __FUNCTION__;
    // Stream should be stopped first!
    assert(mRunMode == STOPPED);

    if (isOpen()) {
        LOG(DEBUG) << "closing video device file handle " << mDeviceFd;
        ::close(mDeviceFd);
        mDeviceFd = -1;
    }
}


bool VideoCapture::startStream(std::function<void(VideoCapture*, imageBuffer*, void*, int)> callback) {
    // Set the state of our background thread
    int prevRunMode = mRunMode.fetch_or(RUN);
    if (prevRunMode & RUN) {
        // The background thread is already running, so we can't start a new stream
        LOG(ERROR) << "Already in RUN state, so we can't start a new streaming thread";
        return false;
    }

    // Tell the L4V2 driver to prepare our streaming buffers
    v4l2_requestbuffers bufrequest;
    bufrequest.type = mBuftype;
    bufrequest.memory = mMemtype;
    __u32 mBufCount = 0;
    bufrequest.count = mBufCount = RK_QNX_VIRT ? mGraphicsBuffersvaddr.size() : 4;
    if (ioctl(mDeviceFd, VIDIOC_REQBUFS, &bufrequest) < 0) {
        PLOG(ERROR) << "VIDIOC_REQBUFS failed";
        return false;
    }

    mNumBuffers = bufrequest.count;
    mBufferInfos = std::make_unique<v4l2_buffer[]>(mNumBuffers);
    mBufferPlanes = std::make_unique<v4l2_plane[]>(mNumBuffers);
    mPixelBuffers = std::make_unique<void *[]>(mNumBuffers);

    for (int i = 0; i < mNumBuffers; ++i) {
      // Get the information on the buffer that was created for us
        memset(&mBufferInfos[i], 0, sizeof(v4l2_buffer));
        memset(&mBufferPlanes[i], 0, sizeof(v4l2_plane));
        mBufferInfos[i].type = mBuftype;
        mBufferInfos[i].memory = mMemtype;
        mBufferInfos[i].index = i;
        if (V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE == mBuftype) {
            mBufferInfos[i].m.planes = &mBufferPlanes[i];
            mBufferInfos[i].length = mFormatPlanes;
        }

        if (ioctl(mDeviceFd, VIDIOC_QUERYBUF, &mBufferInfos[i]) < 0) {
            PLOG(ERROR) << "VIDIOC_QUERYBUF failed";
            return false;
        }

#if !RK_QNX_VIRT
        if (V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE == mBuftype) {
            LOG(INFO) << "Buffer description:";
            LOG(INFO) << "  plane: " << mBufferInfos[i].length;
            LOG(INFO) << "  offset: " << mBufferInfos[i].m.planes[0].m.mem_offset;
            LOG(INFO) << "  buffer length: " << mBufferInfos[i].m.planes[0].length;
            LOG(INFO) << "  flags : " << std::hex << mBufferInfos[i].flags;

            // Get a pointer to the buffer contents by mapping into our address space
            mBufferLength = mBufferInfos[i].m.planes[0].length;
            mPixelBuffers[i] = mmap(
                NULL,
                mBufferInfos[i].m.planes[0].length,
                PROT_READ | PROT_WRITE,
                MAP_SHARED,
                mDeviceFd,
                mBufferInfos[i].m.planes[0].m.mem_offset
            );
        } else if (V4L2_BUF_TYPE_VIDEO_CAPTURE == mBuftype) {
            LOG(INFO) << "Buffer description:";
            LOG(INFO) << "  buffer length: " << mBufferInfos[i].length;
            LOG(INFO) << "  offset: " << mBufferInfos[i].m.offset;
            LOG(INFO) << "  flags : " << std::hex << mBufferInfos[i].flags;

            // Get a pointer to the buffer contents by mapping into our address space
            mBufferLength = mBufferInfos[i].length;
            mPixelBuffers[i] = mmap(
                NULL,
                mBufferInfos[i].length,
                PROT_READ | PROT_WRITE,
                MAP_SHARED,
                mDeviceFd,
                mBufferInfos[i].m.offset
            );
        }

        if(mPixelBuffers[i] == MAP_FAILED) {
            PLOG(ERROR) << "mmap() failed";
            return false;
        }

        memset(mPixelBuffers[i], 0, mBufferInfos[i].length);
        LOG(INFO) << "Buffer mapped at " << mPixelBuffers[i];
#else
        {
            std::unique_lock<std::mutex> glock(graphicsbuffer_lock);
            // Set the userptr to pass the vaddr down to kernel module
            mBufferInfos[i].m.userptr = reinterpret_cast<unsigned long>(mGraphicsBuffersvaddr[i]);
        }
#endif
        // Queue the first capture buffer
        if (ioctl(mDeviceFd, VIDIOC_QBUF, &mBufferInfos[i]) < 0) {
            PLOG(ERROR) << "VIDIOC_QBUF failed";
            return false;
        }
    }

    // Start the video stream
    const int type = mBuftype;
    if (ioctl(mDeviceFd, VIDIOC_STREAMON, &type) < 0) {
        PLOG(ERROR) << "VIDIOC_STREAMON failed";
        return false;
    }

    // Remember who to tell about new frames as they arrive
    mCallback = callback;

    // Fire up a thread to receive and dispatch the video frames
    mCaptureThread = std::thread([this]() mutable { collectFrames(); });

    LOG(DEBUG) << "Stream started.";
    return true;
}


void VideoCapture::stopStream() {
    // Tell the background thread to stop
    int prevRunMode = mRunMode.fetch_or(STOPPING);
    if (prevRunMode == STOPPED) {
        // The background thread wasn't running, so set the flag back to STOPPED
        mRunMode = STOPPED;
    } else if (prevRunMode & STOPPING) {
        LOG(ERROR) << "stopStream called while stream is already stopping.  "
                   << "Reentrancy is not supported!";
        return;
    } else {
        // Block until the background thread is stopped
        if (mCaptureThread.joinable()) {
#if RK_QNX_VIRT
            returnFirstDequeuedFrame();             // To unblock the capture thread if it is blocked on ioctl(VIDIOC_DQBUF)
#endif
            mCaptureThread.join();
        }

        // Stop the underlying video stream (automatically empties the buffer queue)
        const int type = mBuftype;
        if (ioctl(mDeviceFd, VIDIOC_STREAMOFF, &type) < 0) {
            PLOG(ERROR) << "VIDIOC_STREAMOFF failed";
        }

        LOG(DEBUG) << "Capture thread stopped.";
    }

#if !RK_QNX_VIRT
    for (int i = 0; i < mNumBuffers; ++i) {
        // Unmap the buffers we allocated
        munmap(mPixelBuffers[i], mBufferLength);
    }
#endif

    // Tell the L4V2 driver to release our streaming buffers
    v4l2_requestbuffers bufrequest;
    bufrequest.type = mBuftype;
    bufrequest.memory = mMemtype;
    bufrequest.count = 0;
    ioctl(mDeviceFd, VIDIOC_REQBUFS, &bufrequest);

    // Drop our reference to the frame delivery callback interface
    mCallback = nullptr;

    // Release capture buffers
    mNumBuffers = 0;
    mBufferInfos = nullptr;
    mPixelBuffers = nullptr;
    mGraphicsBuffersvaddr.clear();
}

#if RK_QNX_VIRT
bool VideoCapture::returnFirstDequeuedFrame() {
    std::lock_guard<std::mutex> lock(mAccessLock);
    if (mFrames.empty()) return true;

    int id = *mFrames.begin();
    if (ioctl(mDeviceFd, VIDIOC_QBUF, &mBufferInfos[id]) < 0) {
        PLOG(ERROR) << "VIDIOC_QBUF failed";
        return false;
    }
    // Remove ID of returned buffer from the set
    mFrames.erase(id);

    return true;
}
#endif

bool VideoCapture::returnFrame(int id) {
    if (mFrames.find(id) == mFrames.end()) {
        LOG(WARNING) << "Invalid request to return a buffer " << id << " is ignored.";
        return false;
    }

#if RK_QNX_VIRT
    if (mRunMode != RUN) return false;
#endif
    // Requeue the buffer to capture the next available frame
    if (ioctl(mDeviceFd, VIDIOC_QBUF, &mBufferInfos[id]) < 0) {
        PLOG(ERROR) << "VIDIOC_QBUF failed";
        return false;
    }

    // Remove ID of returned buffer from the set
    mFrames.erase(id);

    return true;
}


// This runs on a background thread to receive and dispatch video frames
void VideoCapture::collectFrames() {
    struct pollfd pollfds[1];
    bool has_data{false};

    pollfds[0].fd = mDeviceFd;
    pollfds[0].events = POLLIN | POLLHUP;

    // Run until our atomic signal is cleared
    while (mRunMode == RUN) {
        struct v4l2_plane planes[mFormatPlanes];
        struct v4l2_buffer buf = {
            .type   = mBuftype,
            .memory = mMemtype
        };

        if (V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE == mBuftype) {
            buf.m.planes = planes;
            buf.length = mFormatPlanes;
        }
        int ret = TEMP_FAILURE_RETRY(poll(pollfds, 1, 600));
        if (ret < 0) {
            PLOG(ERROR) << "Error polling V4L2 device";
            break;
        }
        switch (pollfds[0].revents & (POLLIN | POLLHUP)) {
            case POLLIN:
                has_data = true;
                break;
            case POLLRDHUP:
                LOG(DEBUG) << "VideoCapture POLLRDHUP";
                has_data = false;
                break;
            default:
                LOG(DEBUG) << "VideoCapture POLL unknown(" << std::hex << pollfds[0].revents << ")";
                has_data = false;
                break;
        }

        if (!has_data && ret == 0) {
            LOG(DEBUG) << "VideoCapture POLL timeout, continue";
            continue;
        }

        // Wait for a buffer to be ready
        if (TEMP_FAILURE_RETRY(ioctl(mDeviceFd, VIDIOC_DQBUF, &buf) < 0)) {
            PLOG(ERROR) << "VIDIOC_DQBUF failed";
            break;
        }

#if RK_QNX_VIRT
        {
            std::lock_guard<std::mutex> lock(mAccessLock);
            mFrames.insert(buf.index);
        }
#else
        mFrames.insert(buf.index);
#endif

        // Update a frame metadata
        if (V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE == mBuftype) {
            memcpy(&mBufferPlanes[buf.index], buf.m.planes, sizeof(v4l2_plane) * buf.length);
            mBufferInfos[buf.index] = buf;
            mBufferInfos[buf.index].m.planes = &mBufferPlanes[buf.index];
        } else if (V4L2_BUF_TYPE_VIDEO_CAPTURE == mBuftype)
            mBufferInfos[buf.index] = buf;

        // If a callback was requested per frame, do that now
        if (mCallback) {
            mCallback(this, &buf, RK_QNX_VIRT ? mGraphicsBuffersvaddr[buf.index] : mPixelBuffers[buf.index], buf.index);
        }
    }

    // Mark ourselves stopped
    LOG(DEBUG) << "VideoCapture thread ending";
    mRunMode = STOPPED;
}

#if RK_QNX_VIRT
void VideoCapture::UpdateGraphicsBuffer() {
    android::GraphicBufferMapper &mapper = android::GraphicBufferMapper::get();
    mGraphicsBuffersvaddr.clear();
    void *targetPixels = nullptr;

    for( size_t i = 0; i < mBuffers.size(); i++) {
        mapper.lock(mBuffers[i].handle,
                GRALLOC_USAGE_SW_WRITE_OFTEN | GRALLOC_USAGE_SW_READ_NEVER,
                android::Rect(mWidth, mHeight),
                (void **) &targetPixels);

        size_t bufsize = mWidth*mHeight*4;      // RGBA_8888 buffer size
        LOG(INFO) << __func__ << "() : gralloc vaddr=" << targetPixels << ", bufsize=" << bufsize;
        if( targetPixels ) {
            std::unique_lock<std::mutex> glock(graphicsbuffer_lock);
            memset (targetPixels, 0, bufsize);
            mGraphicsBuffersvaddr.push_back(targetPixels);
        }
        mapper.unlock(mBuffers[i].handle);
    }
    LOG(INFO) << __func__ << "(): " << " mGraphicsBuffersvaddr.size()=" << mGraphicsBuffersvaddr.size();
}
#endif


int VideoCapture::setParameter(v4l2_control& control) {
    int status = ioctl(mDeviceFd, VIDIOC_S_CTRL, &control);
    if (status < 0) {
        PLOG(ERROR) << "Failed to program a parameter value "
                    << "id = " << std::hex << control.id;
    }

    return status;
}


int VideoCapture::getParameter(v4l2_control& control) {
    int status = ioctl(mDeviceFd, VIDIOC_G_CTRL, &control);
    if (status < 0) {
        PLOG(ERROR) << "Failed to read a parameter value"
                    << " fd = " << std::hex << mDeviceFd
                    << " id = " << control.id;
    }

    return status;
}


std::set<uint32_t> VideoCapture::enumerateCameraControls() {
    // Retrieve available camera controls
    struct v4l2_queryctrl ctrl = {
        .id = V4L2_CTRL_FLAG_NEXT_CTRL
    };

    std::set<uint32_t> ctrlIDs;
    while (0 == ioctl(mDeviceFd, VIDIOC_QUERYCTRL, &ctrl)) {
        if (!(ctrl.flags & V4L2_CTRL_FLAG_DISABLED)) {
            ctrlIDs.emplace(ctrl.id);
        }

        ctrl.id |= V4L2_CTRL_FLAG_NEXT_CTRL;
    }

    if (errno != EINVAL) {
        PLOG(WARNING) << "Failed to run VIDIOC_QUERYCTRL";
    }

    return std::move(ctrlIDs);
}
