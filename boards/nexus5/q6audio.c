#include "nexus5.h"
#include "platform.h"
#include "qcom/smd.h"
#include "wire.h"

/* Playback through the audio DSP, as the stock kernel sets it up for the
 * loudspeaker (sound/soc/msm/qdsp6v2/q6afe.c, q6adm.c, q6asm.c and
 * msm-pcm-routing-v2.c, with include/sound/apr_audio-v2.h's layouts): the
 * AFE's SLIMbus port 0 (SLIMBUS_0_RX) configured for one 16-bit channel at
 * 48 kHz on the codec's SLIMbus channel and started; an ADM device session
 * (COPP) on it with the default topology; an ASM stream (session 1, stream
 * 1) taking 16-bit PCM from shared memory, routed by the ADM's matrix to
 * the COPP; the shared memory mapped once; then buffers written, each
 * answered by a write-done event when the DSP has read it.
 *
 * These services are reached through APR, the DSP's packet router, on the
 * SMD channel "apr_audio_svc" (arch/arm/mach-msm/qdsp6v2/apr.c, apr_tal.c):
 * a packet is a 20-byte header (its kind, header length and version; its
 * size; the source service, domain and port; the destination's; a token; an
 * opcode) and a payload. Commands go to the DSP's domain (4) from the apps
 * processor's (5); each is answered by a basic result (the command's opcode
 * and a status) or a response of its own, matched here by opcode and token.
 * Events arrive the same way. Polled on CPU 0. */
enum {
    HEADER = 20,
    SEQUENCED_COMMAND = 0x0250, /* message type 2, header 5 words, version 0 */
    DOMAIN_ADSP = 4,
    DOMAIN_APPS = 5,
    BASIC_RESULT = 0x000110e8,
    ANSWER_US = 1000000,
    SVC_AFE = 4,
    SVC_ASM = 7,
    SVC_ADM = 8,
    SLIMBUS_0_RX = 0x4000,
    AFE_PORT_CMD_SET_PARAM_V2 = 0x000100ef,
    AFE_PORT_CMD_DEVICE_START = 0x000100e5,
    AFE_PORT_CMD_DEVICE_STOP = 0x000100e6,
    AFE_MODULE_AUDIO_DEV_INTERFACE = 0x0001020c,
    AFE_PARAM_ID_SLIMBUS_CONFIG = 0x00010212,
    ADM_CMD_DEVICE_OPEN_V5 = 0x00010326,
    ADM_CMD_DEVICE_CLOSE_V5 = 0x00010327,
    ADM_CMDRSP_DEVICE_OPEN_V5 = 0x00010329,
    ADM_CMD_MATRIX_MAP_ROUTINGS_V5 = 0x00010325,
    DEFAULT_COPP_TOPOLOGY = 0x00010be3,
    ASM_STREAM_CMD_OPEN_WRITE_V3 = 0x00010db3,
    ASM_STREAM_CMD_CLOSE = 0x00010bcd,
    ASM_DATA_CMD_MEDIA_FMT_UPDATE_V2 = 0x00010d98,
    ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2 = 0x00010da5,
    ASM_STREAM_POSTPROC_TOPO_ID_DEFAULT = 0x00010be4,
    ASM_CMD_SHARED_MEM_MAP_REGIONS = 0x00010d92,
    ASM_CMDRSP_SHARED_MEM_MAP_REGIONS = 0x00010d93,
    ASM_SESSION_CMD_RUN_V2 = 0x00010daa,
    ASM_DATA_CMD_WRITE_V2 = 0x00010dab,
    ASM_DATA_EVENT_WRITE_DONE_V2 = 0x00010d99,
    SHMEM8_4K_POOL = 3,
    PCM_CHANNEL_FC = 3,
    SESSION = 1,
    STREAM_PORT = SESSION << 8 | 1,
    RATE = 48000
};

static uint16_t copp;
static uint32_t memory_handle;

/* The answer being waited for: a basic result to this opcode, or a
 * response with its own opcode, carrying this token. */
static uint32_t awaited_opcode, awaited_response, awaited_token;
static bool answered;
static uint32_t answer_status;
static uint8_t answer[64] __attribute__((aligned(4)));

static void receive(const uint8_t *packet, unsigned size) {
    unsigned header = (packet[0] >> 4 & 15) * 4;
    if (size < HEADER || header < HEADER || header > size || le16(packet + 2) > size) return;
    uint32_t opcode = le32(packet + 16), token = le32(packet + 12);
    const uint8_t *payload = packet + header;
    unsigned length = size - header;
    if (opcode == BASIC_RESULT && length >= 8 && le32(payload) == awaited_opcode &&
        token == awaited_token && !answered) {
        answer_status = le32(payload + 4);
        answered = true;
    } else if (awaited_response && opcode == awaited_response && token == awaited_token &&
               !answered) {
        memset(answer, 0, sizeof(answer));
        memcpy(answer, payload, length < sizeof(answer) ? length : sizeof(answer));
        answer_status = 0;
        answered = true;
    } else if (opcode == ASM_DATA_EVENT_WRITE_DONE_V2 && length >= 16) nexus5_audio_period_done();
}

static struct nexus5_adsp_link link = {.name = "apr_audio_svc", .receive = receive};

bool nexus5_q6_poll(void) { return nexus5_adsp_poll(&link); }

/* A packet to service svc at port, with the header filled in. */
static bool send(uint8_t *packet, unsigned size, uint8_t svc, uint16_t port, uint32_t token,
                 uint32_t opcode) {
    put16(packet, SEQUENCED_COMMAND);
    put16(packet + 2, (uint16_t)size);
    packet[4] = svc;
    packet[5] = DOMAIN_APPS;
    put16(packet + 6, port);
    packet[8] = svc;
    packet[9] = DOMAIN_ADSP;
    put16(packet + 10, port);
    put32(packet + 12, token);
    put32(packet + 16, opcode);
    for (uint64_t start = time_us();;) {
        if (!nexus5_q6_poll()) return false;
        if (link.state == NEXUS5_LINK_OPEN) {
            int status = smd_send(&link.channel, packet, size, time_us());
            if (status == SMD_OK) return true;
            if (status != SMD_AGAIN) return false;
        }
        if (!nexus5_adsp_waiting(start, ANSWER_US)) return false;
    }
}

/* A command and its answer: a basic result, success when its status is 0,
 * or the response, whose payload answer then holds. */
static bool ask(uint8_t *packet, unsigned size, uint8_t svc, uint16_t port, uint32_t token,
                uint32_t opcode, uint32_t response) {
    awaited_opcode = opcode;
    awaited_response = response;
    awaited_token = token;
    answered = false;
    if (!send(packet, size, svc, port, token, opcode)) return false;
    for (uint64_t start = time_us(); !answered;) {
        if (!nexus5_q6_poll()) return false;
        if (!answered && !nexus5_adsp_waiting(start, ANSWER_US)) return false;
    }
    awaited_opcode = awaited_response = 0;
    return !answer_status;
}

/* A command answered by success (a basic result of 0). */
static bool command(uint8_t *packet, unsigned size, uint8_t svc, uint16_t port, uint32_t token,
                    uint32_t opcode) {
    return ask(packet, size, svc, port, token, opcode, 0);
}

/* The AFE's port: its SLIMbus configuration (the payload the union of
 * port configurations fills, 32 bytes) and start. */
bool nexus5_q6_afe_start(uint8_t channel) {
    uint8_t p[80] = {0};
    put16(p + 20, SLIMBUS_0_RX);
    put16(p + 22, 12 + 32);
    put32(p + 36, AFE_MODULE_AUDIO_DEV_INTERFACE);
    put32(p + 40, AFE_PARAM_ID_SLIMBUS_CONFIG);
    put16(p + 44, 32);
    put32(p + 48, 1);  /* the configuration's minor version */
    put16(p + 52, 0);  /* AFE_SLIMBUS_DEVICE_1 */
    put16(p + 54, 16); /* bits */
    put16(p + 56, 0);  /* PCM */
    put16(p + 58, 1);  /* one channel */
    p[60] = channel;   /* the shared channel's number */
    put32(p + 68, RATE);
    if (!command(p, sizeof(p), SVC_AFE, 0, 0, AFE_PORT_CMD_SET_PARAM_V2)) return false;
    uint8_t start[24] = {0};
    put16(start + 20, SLIMBUS_0_RX);
    return command(start, sizeof(start), SVC_AFE, 0, 0, AFE_PORT_CMD_DEVICE_START);
}

void nexus5_q6_afe_stop(void) {
    uint8_t stop[24] = {0};
    put16(stop + 20, SLIMBUS_0_RX);
    (void)command(stop, sizeof(stop), SVC_AFE, 0, 0, AFE_PORT_CMD_DEVICE_STOP);
}

/* The ASM stream: opened for PCM into the matrix, then the ADM's COPP on the
 * port with the stream routed to it, then the stream's format. */
bool nexus5_q6_open(void) {
    uint8_t open[36] = {0};
    put16(open + 26, 16);
    put32(open + 28, ASM_STREAM_POSTPROC_TOPO_ID_DEFAULT);
    put32(open + 32, ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2);
    if (!command(open, sizeof(open), SVC_ASM, STREAM_PORT, SESSION, ASM_STREAM_CMD_OPEN_WRITE_V3))
        return false;
    uint8_t device[48] = {0};
    put16(device + 22, 1); /* playback */
    put16(device + 24, SLIMBUS_0_RX);
    put16(device + 26, 0xffff);
    put32(device + 28, DEFAULT_COPP_TOPOLOGY);
    put16(device + 32, 1);
    put16(device + 34, 16);
    put32(device + 36, RATE);
    device[40] = PCM_CHANNEL_FC;
    /* Answered by the COPP's status and number. */
    if (!ask(device, sizeof(device), SVC_ADM, SLIMBUS_0_RX, SLIMBUS_0_RX, ADM_CMD_DEVICE_OPEN_V5,
             ADM_CMDRSP_DEVICE_OPEN_V5) ||
        le32(answer))
        return false;
    copp = le16(answer + 4);
    uint8_t route[36] = {0};
    put32(route + 20, 0); /* the audio RX matrix */
    put32(route + 24, 1);
    put16(route + 28, SESSION);
    put16(route + 30, 1);
    put16(route + 32, copp);
    if (!command(route, sizeof(route), SVC_ADM, copp, 0, ADM_CMD_MATRIX_MAP_ROUTINGS_V5))
        return false;
    uint8_t format[44] = {0};
    put32(format + 20, 44 - 20 - 4);
    put16(format + 24, 1);
    put16(format + 26, 16);
    put32(format + 28, RATE);
    put16(format + 32, 1);
    format[36] = PCM_CHANNEL_FC;
    return command(format, sizeof(format), SVC_ASM, STREAM_PORT, SESSION,
                   ASM_DATA_CMD_MEDIA_FMT_UPDATE_V2);
}

/* The shared memory the stream reads, mapped into the DSP once. */
bool nexus5_q6_map(uint32_t address, uint32_t size) {
    if (memory_handle) return true;
    uint8_t map[40] = {0};
    put16(map + 20, SHMEM8_4K_POOL);
    put16(map + 22, 1);
    put32(map + 28, address);
    put32(map + 36, size);
    if (ask(map, sizeof(map), SVC_ASM, 0, SESSION << 8, ASM_CMD_SHARED_MEM_MAP_REGIONS,
            ASM_CMDRSP_SHARED_MEM_MAP_REGIONS))
        memory_handle = le32(answer);
    return memory_handle != 0;
}

bool nexus5_q6_run(void) {
    uint8_t run[32] = {0};
    return command(run, sizeof(run), SVC_ASM, STREAM_PORT, SESSION, ASM_SESSION_CMD_RUN_V2);
}

/* A buffer of the mapped memory for the stream, without a timestamp; its
 * token comes back in the write-done event. */
bool nexus5_q6_write(uint32_t address, uint32_t size, uint32_t token) {
    uint8_t write[52] = {0};
    put32(write + 20, address);
    put32(write + 28, memory_handle);
    put32(write + 32, size);
    put32(write + 36, token);
    return send(write, sizeof(write), SVC_ASM, STREAM_PORT, token, ASM_DATA_CMD_WRITE_V2);
}

/* The stream, then the COPP closed. */
void nexus5_q6_close(void) {
    uint8_t close[20] = {0};
    (void)command(close, sizeof(close), SVC_ASM, STREAM_PORT, SESSION, ASM_STREAM_CMD_CLOSE);
    uint8_t device[20] = {0};
    (void)command(device, sizeof(device), SVC_ADM, copp, SLIMBUS_0_RX, ADM_CMD_DEVICE_CLOSE_V5);
}
