/* ARM32 little-endian, NA 74.00.324A public AAP IPC client ABI. */
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

struct wifi_info {
    char ip[128];
    uint32_t port;
    char bssid[128], ssid[128], password[256];
    uint32_t security, channel_count, channels[10], receive_window;
};
struct attributes {
    char vehicle_make[256], model[256], year[256], unused_text[256], vehicle_id[256];
    uint32_t driver_position;
    char build[256], version[256], bluetooth_mac[256];
    uint32_t pairing_count, pairing_methods[4];
    uint8_t remaining[0xbf0 - 0x818];
};
struct device {
    uint32_t transport;
    char name[64], serial[64];
    uint16_t vid, pid;
};
struct stream {
    uint8_t set_priority;
    int32_t priority;
    uint32_t policy;
    uint8_t set_affinity;
    int32_t cpu;
};
struct start_info {
    uint8_t options[20];
    struct device phone;
    struct stream streams[7];
    uint8_t tail[8];
};
struct session_info {
    uint32_t state, detail;
};
typedef int (*event_cb)(void *, const void *);
typedef int (*stream_cb)(void *, uint32_t, uint32_t);
struct callbacks {
    int (*error)(void *, int, const char *);
    int (*status)(void *, const struct session_info *);
    stream_cb stream, projection, audio;
    event_cb pairing, auth, unused, media, phone, rest[9];
};
#define VERIFY(name, expression) typedef char check_##name[(expression) ? 1 : -1]
VERIFY(attributes, sizeof(struct attributes) == 0xbf0);
VERIFY(pairing, offsetof(struct attributes, pairing_count) == 0x804);
VERIFY(wifi, sizeof(struct wifi_info) == 0x2b8);
VERIFY(callbacks, sizeof(struct callbacks) == 0x4c);
VERIFY(device, sizeof(struct device) == 0x88);
VERIFY(start, sizeof(struct start_info) == 0x130);
VERIFY(streams, offsetof(struct start_info, streams) == 0x9c);

extern int aap_create_session(const char *, const struct wifi_info *, const struct callbacks *, void **);
extern int aap_set_cert_verification_time(void **, time_t);
extern int aap_stop_session(void **);
extern int aap_set_attributes(void **, const struct attributes *);
extern int aap_start_session(void **, const struct start_info *);

static sem_t connected, disconnected, stopped;

static void wait_event(sem_t *event)
{
    while (sem_wait(event) != 0)
        if (errno != EINTR) {
            perror("sem_wait");
            exit(1);
        }
}

static int status(void *user, const struct session_info *info)
{
    (void)user;
    if (!info)
        return 0;
#ifdef WAA_PING_TEST
    if (info->state == 0x300) {
        struct timespec ts;
        if (clock_gettime(CLOCK_MONOTONIC, &ts)) abort();
        printf("status %#x detail %#x mono=%ld.%09ld\n", info->state, info->detail, (long)ts.tv_sec, ts.tv_nsec);
    } else
#endif
        printf("status %#x detail %#x\n", info->state, info->detail);
    if (info->state == 0x303)
        sem_post(&connected);
    if (info->state == 0x300)
        sem_post(&disconnected);
    if (info->state == 0)
        sem_post(&stopped);
    return 0;
}

static int error(void *user, int code, const char *text)
{
    (void)user;
    fprintf(stderr, "receiver error %#x %s\n", code, text ? text : "");
    return 0;
}

static int stream(void *user, uint32_t kind, uint32_t value)
{
    (void)user; (void)kind; (void)value;
    return 0;
}

static int event(void *user, const void *data)
{
    (void)user; (void)data;
    return 0;
}

/* Media cases (mode "derived", media.py): jciAAPA's RaceAap::AudioSetup answers the receiver's audio setup
 * event with aap_audio_setup(session, stream, 1); without it the receiver never starts the media player. */
extern int aap_audio_setup(void **, uint32_t, uint8_t);
static void *g_session;
static int g_grant;
static void *audio_grant(void *arg)
{
    uint32_t kind = (uint32_t)(uintptr_t)arg;
    usleep(50000);
    int rc = aap_audio_setup(&g_session, kind, 1);
    printf("audio setup %#x result %#x\n", kind, rc);
    return NULL;
}
static int audio(void *user, uint32_t kind, uint32_t value)
{
    (void)user;
    printf("audio event %#x %#x\n", kind, value);
    pthread_t t;
    if (g_grant && value == 1 && !pthread_create(&t, NULL, audio_grant, (void *)(uintptr_t)kind)) pthread_detach(t);
    return 0;
}

int main(int argc, char **argv)
{
    struct wifi_info wifi = {
        .ip = "127.0.0.1", .bssid = "02:00:00:00:00:01", .ssid = "offline",
        .password = "offline-only", .security = 8, .channel_count = 1,
        .channels = {6}, .receive_window = 262144,
    };
    struct callbacks callbacks = {
        .error = error, .status = status, .stream = stream, .projection = stream,
        .audio = audio, .pairing = event, .auth = event, .media = event, .phone = event,
    };
    struct attributes attributes = {
        .vehicle_make = "Test", .model = "Loopback", .year = "2019",
        .vehicle_id = "offline", .driver_position = 2, .build = "test",
        .version = "1", .bluetooth_mac = "02:00:00:00:00:02",
        .pairing_count = 1, .pairing_methods = {5},
    };
    struct start_info start = {
        .phone = {.transport = 2, .name = "Loopback", .serial = "offline-test"},
        .streams = {[3] = {1, 15, 1, 1, 0}, [4] = {1, 15, 1, 1, 0},
                    [6] = {1, 16, 1, 1, 0}},
    };
    void *session = NULL;
    if (argc != 3)
        return 1;
    const char *mode = argv[2];
    /* derived: the installer's derived file at its car path, which the AAC adapter in aap_service recognises */
    const char *xml = !strcmp(mode, "stock") ? "/etc/aap_system_attributes.xml"
                    : !strncmp(mode, "derived", 7) ? "/data_persist/mx5-aa-dr/waa/aap-ucp.aac.xml" : "/tmp/fixture.xml";
    if (sem_init(&connected, 0, 0) || sem_init(&disconnected, 0, 0) || sem_init(&stopped, 0, 0))
        return 1;
    wifi.port = strtoul(argv[1], NULL, 10);
    if (!wifi.port || wifi.port > 65535)
        return 1;
    int two = !strcmp(mode, "derived2"); /* media.py: two sessions in one receiver (the phone drops, jciAAPA restarts) */
    alarm(!strncmp(mode, "derived", 7) || !strcmp(mode, "ping") ? 300 : 30); /* media may wait for routed output and Stop acknowledgements */
    g_grant = !strncmp(mode, "derived", 7);
    int rc = aap_create_session(xml, &wifi, &callbacks, &session);
    printf("create %#x\n", rc);
    if (rc || !session)
        return 1;
    g_session = session;
    rc = aap_set_attributes(&session, &attributes);
    printf("attributes %#x\n", rc);
    if (rc)
        return 1;
    wait_event(&connected);
    time_t verification_time = time(NULL);
    if (!strcmp(mode, "expired"))
        verification_time += 3 * 86400;
    rc = aap_set_cert_verification_time(&session, verification_time);
    printf("set certificate time %#x\n", rc);
    if (rc)
        return 1;
    rc = aap_start_session(&session, &start);
    printf("start transport 2 result %#x\n", rc);
    if (rc)
        return 1;
    wait_event(&disconnected);
    if (!strcmp(mode, "reconnect")) {
        rc = aap_start_session(&session, &start);
        printf("start before stop result %#x\n", rc);
        if (rc != 0x117)
            return 1;
    }
    rc = aap_stop_session(&session);
    printf("stop result %#x\n", rc);
    if (rc)
        return 1;
    wait_event(&stopped);
    if (!strcmp(mode, "reconnect") || two) {
        wait_event(&connected);
        rc = aap_start_session(&session, &start);
        printf("restart transport 2 result %#x\n", rc);
    } else if (!strcmp(mode, "usb")) {
        start.phone.transport = 1;
        start.phone.vid = 0x18d1;
        start.phone.pid = 0x2d00;
        rc = aap_start_session(&session, &start);
        printf("start transport 1 result %#x\n", rc);
    }
    if (rc)
        return 1;
    /* The host terminates both processes after checking asynchronous results. */
    pause();
    return 0;
}
