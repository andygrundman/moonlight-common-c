// Exercise real connection teardown and the next start without opening sockets.
#include "Limelight-internal.h"
#include "../src/FrameTiming.c"

static bool delivered;
static bool reachedRestart;
static bool cleanOnRestart;

static void deliverLastPacket(void) {
    // A final in-flight frame processed just before the control thread joins.
    uint8_t packet[18] = {1, 1, 42};
    delivered = true;
    processFrameTimingPayload(packet, sizeof(packet));
}

static int inspectRestart(void) {
    reachedRestart = true;
    cleanOnRestart = !newest.valid && !history[42].valid;
    return -123;
}

// Only the control stream needs a simulated shutdown action.
#define stopControlStream deliverLastPacket
#define destroyInputStream() ((void)0)
#define destroyVideoStream() ((void)0)
#define destroyControlStream() ((void)0)
#define destroyAudioStream() ((void)0)
#define cleanupPlatform() ((void)0)
#define initializePlatform inspectRestart
#include "../src/Connection.c"

int main(void) {
    if (resetFrameTiming() != 0)
        return 2;
    stage = STAGE_CONTROL_STREAM_START;
    LiStopConnection();
    bool cleanOnStop = !newest.valid && !history[42].valid;

    SERVER_INFORMATION server;
    STREAM_CONFIGURATION config;
    memset(&server, 0xff, sizeof(server));
    memset(&config, 0xff, sizeof(config));
    LiInitializeServerInformation(&server);
    LiInitializeStreamConfiguration(&config);
    if (server.sptpPort != 0 || config.frameTimingIntervalMs != 0)
        return 2;
    server.address = "127.0.0.1";
    server.serverInfoAppVersion = "7.1.431.0";
    server.rtspSessionUrl = "";
    server.serverCodecModeSupport = SCM_H264;
    config.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
    config.packetSize = 1024;
    config.frameTimingIntervalMs = 17;
    int result = LiStartConnection(&server, &config, NULL, NULL, NULL, NULL, 0, NULL, 0);
    fprintf(stderr, "late packet delivered=%d, clean on stop=%d, clean on restart=%d\n", delivered, cleanOnStop,
            cleanOnRestart);
    if (StreamConfig.frameTimingIntervalMs != 17)
        return 1;
    return !(delivered && cleanOnStop && reachedRestart && cleanOnRestart && result == -123);
}
