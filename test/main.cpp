#include <android/hardware/automotive/evs/1.0/IEvsEnumerator.h>
#include <log/log.h>

#define EVS_SERVICE_NAME "default"

using android::hardware::automotive::evs::V1_0::IEvsEnumerator;
using android::hardware::automotive::evs::V1_0::IEvsCameraStream;
using android::hardware::automotive::evs::V1_0::IEvsCamera;
using android::hardware::automotive::evs::V1_0::CameraDesc;
using android::hardware::automotive::evs::V1_0::BufferDesc;
using android::hardware::Return;
using ::android::hardware::Void;
using android::hardware::hidl_vec;

class StreamHandler : public IEvsCameraStream {
public:
    StreamHandler(android::sp <IEvsCamera> pCamera) : mCamera(pCamera) {
        ALOGD("StreamHandler created");
    }

private:
    Return<void> deliverFrame(const BufferDesc& buffer)  override {
        ALOGD("Received frame of %ux%u, size=%u", buffer.width, buffer.height, buffer.pixelSize);
        mCamera->doneWithFrame(buffer);
        return Void();
    }

    android::sp <IEvsCamera>    mCamera;
};

android::sp<IEvsEnumerator> pEvs;
android::sp<StreamHandler> pStreamHandler;

int main() {
    // Get the EVS manager service
    ALOGD("Acquiring EVS Enumerator");
    pEvs = IEvsEnumerator::getService(EVS_SERVICE_NAME);
    if (pEvs.get() == nullptr) {
        ALOGE("getService: %s , returned null, exiting", EVS_SERVICE_NAME);
        return EXIT_FAILURE;
    }

    pEvs->getCameraList([](hidl_vec<CameraDesc> cameraList) {
        ALOGD("Camera list callback received %zu cameras", cameraList.size());
        for (auto&& cam: cameraList) {
            ALOGD("Found camera %s",  cam.cameraId.c_str());
        }
    });

    auto cam = IEvsCamera::castFrom(pEvs->openCamera("/dev/video41")).withDefault(nullptr);
    if (cam == nullptr) {
        ALOGE("Failed to open camera");
        return EXIT_FAILURE;
    }

    pStreamHandler = new StreamHandler(cam);

    cam->getCameraInfo([](CameraDesc desc) {
        ALOGD("Camera info callback received");
        ALOGD("Camera ID: %s", desc.cameraId.c_str());
    });

    cam->setMaxFramesInFlight(4);
    cam->startVideoStream(pStreamHandler);

    sleep(10);
    
    cam->stopVideoStream();

    pEvs->closeCamera(cam);

    return 0;
}