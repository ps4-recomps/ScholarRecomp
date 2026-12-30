/* Offline stand-ins for the online libraries (PSN, HTTP/SSL, networking, voice chat, the online
 * dialogs) and the POSIX socket calls. Online play is out of scope (docs/decisions.md), so the
 * console looks signed out and without a network. Every bound import gets its own slot, so the
 * log names each one the first time the game calls it.
 *
 * Return values (hypothesis, to be checked against the game's behaviour): set-up and tear-down
 * calls (Initialize, Register, Set, Abort, Delete, ...) succeed; everything else in the PSN
 * libraries returns SCE_NP_ERROR_SIGNED_OUT, in the network libraries a generic error. */
#include "runtime.h"
#include <stdio.h>
#include <string.h>
#include <pthread.h>

#define NP_SIGNED_OUT ((int32_t)0x80550006)
#define GENERIC_ERROR ((int32_t)0x80020005) /* EIO in the kernel's error space */
#define GUEST_ENETDOWN 50                     /* FreeBSD errno values */
#define GUEST_ENOTSOCK 38

static const char *const online_libraries[] = {
    "libSceNpParty", "libSceNpTus", "libSceNpMatching2", "libSceNpScore", "libSceNpWebApi",
    "libSceNpCommerce", "libSceNpAuth", "libSceNpManager", "libSceNpUtility", "libSceNpSns",
    "libSceNpSnsFacebookDialog", "libSceNpProfileDialog", "libSceNpTrophy", "libSceNpSignaling",
    "libSceNpCommon", "libSceInvitationDialog", "libSceGameCustomDataDialog",
    "libSceWebBrowserDialog", "libSceSigninDialog", "libSceHttp", "libSceSsl", "libSceNet",
    "libSceNetCtl", "libSceVoice", "libSceAudioIn",
};
static const char *const succeed_words[] = {
    "Initialize", "Init", "Terminate", "Term", "Finalize", "Register", "Unregister", "Set",
    "Abort", "Delete", "Destroy", "Close", "Shutdown", "Free",
};

#define SLOTS 256
static const char *slot_name[SLOTS];
static int32_t slot_result[SLOTS];
static unsigned slot_calls[SLOTS];
static unsigned slots_used, slots_called;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static int32_t hit(unsigned i) {
    pthread_mutex_lock(&lock);
    if (!slot_calls[i]++) {
        ++slots_called;
        printf("Offline: %s -> %#x (first call)\n", slot_name[i], (unsigned)slot_result[i]);
    }
    pthread_mutex_unlock(&lock);
    return slot_result[i];
}
/* 256 stubs, one per slot, numbered in base 4: offline_0000 ... offline_3333 (slot 0 ... 255). */
#define SLOT(d) ((((d) / 1000) % 10) * 64 + (((d) / 100) % 10) * 16 + (((d) / 10) % 10) * 4 + (d) % 10)
#define S1(i) static ABI int32_t offline_##i(void) { return hit(SLOT(1##i - 10000)); }
#define S4(i) S1(i##0) S1(i##1) S1(i##2) S1(i##3)
#define S16(i) S4(i##0) S4(i##1) S4(i##2) S4(i##3)
#define S64(i) S16(i##0) S16(i##1) S16(i##2) S16(i##3)
S64(0) S64(1) S64(2) S64(3)
#define R1(i) (const void *)offline_##i,
#define R4(i) R1(i##0) R1(i##1) R1(i##2) R1(i##3)
#define R16(i) R4(i##0) R4(i##1) R4(i##2) R4(i##3)
#define R64(i) R16(i##0) R16(i##1) R16(i##2) R16(i##3)
static const void *const slot_function[SLOTS] = {R64(0) R64(1) R64(2) R64(3)};

static int is_online(const char *library) {
    for (size_t i = 0; i < sizeof(online_libraries) / sizeof(*online_libraries); ++i)
        if (!strcmp(library, online_libraries[i])) return 1;
    return 0;
}
static int32_t result_for(const char *symbol, const char *library) {
    for (size_t i = 0; i < sizeof(succeed_words) / sizeof(*succeed_words); ++i)
        if (strstr(symbol, succeed_words[i])) return 0;
    return strncmp(library, "libSceNp", 8) ? GENERIC_ERROR : NP_SIGNED_OUT;
}

/* ---- POSIX sockets: there is no network ---- */
static size_t socket_calls;
static ABI int32_t no_socket(void) {
    __atomic_add_fetch(&socket_calls, 1, __ATOMIC_RELAXED);
    *runtime_errno() = GUEST_ENETDOWN;
    return -1;
}
static ABI int32_t not_a_socket(void) {
    __atomic_add_fetch(&socket_calls, 1, __ATOMIC_RELAXED);
    *runtime_errno() = GUEST_ENOTSOCK;
    return -1;
}
static const RuntimeExport socket_exports[] = {
    {"socket", no_socket}, {"connect", not_a_socket}, {"bind", not_a_socket}, {"listen", not_a_socket},
    {"accept", not_a_socket}, {"send", not_a_socket}, {"sendto", not_a_socket}, {"recv", not_a_socket},
    {"recvfrom", not_a_socket}, {"shutdown", not_a_socket}, {"setsockopt", not_a_socket},
    {"getpeername", not_a_socket}, {"getsockname", not_a_socket}, {"select", not_a_socket},
};

uintptr_t runtime_offline_resolve(const char *name) {
    uintptr_t sock = runtime_lookup(socket_exports, sizeof(socket_exports) / sizeof(*socket_exports), name);
    if (sock) return sock;
    const char *hash = strchr(name, '#');
    if (!hash || !is_online(hash + 1)) return 0;
    pthread_mutex_lock(&lock);
    if (slots_used == SLOTS) {
        pthread_mutex_unlock(&lock);
        fprintf(stderr, "STOP: more than %d offline stubs\n", SLOTS);
        return 0;
    }
    const unsigned i = slots_used++;
    const char *symbol = runtime_import_name(name);
    slot_name[i] = symbol;
    slot_result[i] = result_for(symbol, hash + 1);
    pthread_mutex_unlock(&lock);
    return (uintptr_t)slot_function[i];
}
void runtime_offline_report(void) {
    pthread_mutex_lock(&lock);
    printf("Runtime: offline stubs bound=%u, called=%u; socket calls=%zu\n", slots_used, slots_called, socket_calls);
    pthread_mutex_unlock(&lock);
}
