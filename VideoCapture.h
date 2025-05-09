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
#ifndef ANDROID_HARDWARE_AUTOMOTIVE_EVS_V1_1_VIDEOCAPTURE_H
#define ANDROID_HARDWARE_AUTOMOTIVE_EVS_V1_1_VIDEOCAPTURE_H

#include <atomic>
#include <functional>
#include <set>
#include <thread>

#include <linux/videodev2.h>
#include <ui/GraphicBuffer.h>

typedef v4l2_buffer imageBuffer;

struct BufferRecord {
	buffer_handle_t handle;
	bool inUse;

	explicit BufferRecord(buffer_handle_t h) : handle(h), inUse(false) {};
} ;

class VideoCapture {
public:
    bool open(const char* deviceName, const int32_t width = 0, const int32_t height = 0);
    void close();

    bool startStream(std::function<void(VideoCapture*, imageBuffer*, void*, int)> callback = nullptr);
    void stopStream();

    // Valid only after open()
    __u32   getWidth()          { return mWidth; };
    __u32   getHeight()         { return mHeight; };
    __u32   getStride()         { return mStride; };
    __u32   getV4LFormat()      { return mFormat; };

    // NULL until stream is started
    void* getLatestData() {
        if (mFrames.empty()) {
            // No frame is available
            return nullptr;
        }

        // Return a pointer to the buffer captured most recently
        const int latestBufferId = *mFrames.end();
        return mPixelBuffers[latestBufferId];
    }

    bool isFrameReady()             { return !mFrames.empty(); }
    void markFrameConsumed(int id)  { returnFrame(id); }

    bool isOpen()                   { return mDeviceFd >= 0; }

    int setParameter(struct v4l2_control& control);
    int getParameter(struct v4l2_control& control);
    std::set<uint32_t> enumerateCameraControls();

    // Synchronization necessary to deconflict the capture thread from the main service thread
    // Note that the service interface remains single threaded (ie: not reentrant)
    std::mutex mAccessLock;

    std::vector <BufferRecord> mBuffers;    // Graphics buffers to transfer images
#if RK_QNX_VIRT
    void UpdateGraphicsBuffer();
#endif

private:
    void collectFrames();
    bool returnFrame(int id);

#if RK_QNX_VIRT
    bool returnFirstDequeuedFrame();
#endif

    enum v4l2_buf_type mBuftype;
    enum v4l2_memory   mMemtype;
    int mFormatPlanes = 1;
    int mDeviceFd = -1;
    int mNumBuffers = 0;
    std::unique_ptr<v4l2_buffer[]> mBufferInfos = nullptr;
    std::unique_ptr<v4l2_plane[]> mBufferPlanes = nullptr;
    std::unique_ptr<void*[]>       mPixelBuffers = nullptr;

    __u32   mFormat = 0;
    __u32   mWidth  = 0;
    __u32   mHeight = 0;
    __u32   mStride = 0;
#if !RK_QNX_VIRT
    __u32   mBufferLength = 0;
#endif
    std::function<void(VideoCapture*, imageBuffer*, void*, int)> mCallback;

    std::thread mCaptureThread;             // The thread we'll use to dispatch frames
    std::atomic<int> mRunMode;              // Used to signal the frame loop (see RunModes below)
    std::set<int> mFrames;                  // Set of available frame buffers

    std::mutex graphicsbuffer_lock;
    std::vector<void*> mGraphicsBuffersvaddr;

    // Careful changing these -- we're using bit-wise ops to manipulate these
    enum RunModes {
        STOPPED     = 0,
        RUN         = 1,
        STOPPING    = 2,
    };
};

#endif // ANDROID_HARDWARE_AUTOMOTIVE_EVS_V1_0_VIDEOCAPTURE_
