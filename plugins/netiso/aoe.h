#pragma once
#include "../netcore/peer.h"

#include <stdbool.h>

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

#define AOE_PORT 28842  // xvblade's UDP port, and ours
#define AOE_NAME_MAX 255
#define AOE_TITLE_MAX 127  // UTF-8 bytes; a title is up to 40 UTF-16 characters

typedef struct AOE_TARGET {
    NET_PEER server;
    u16 major;
    u8 minor;
    u8 max_sectors;     // in one ATA read
    bool byte_reads;    // the server has the read by bytes (xvblade since 2026-12-22)
    u16 buffers;
    u64 sectors;
    u64 first_sector; // where the Xbox game data starts (redump images: the game partition); 0 from aoe_find
    char name[AOE_NAME_MAX + 1];
    // From xvblade's config string "<name>\0<title>\0<title id, 8 hex>" (UTF-8);
    // empty and 0 when the server does not know the image's game.
    char title[AOE_TITLE_MAX + 1];
    u32 title_id;
} AOE_TARGET;

int udp_send(const NET_PEER *to, const void *data, u32 length);
int udp_recv(NET_PEER *from, void *data, u32 capacity);
u32 now_us(void);
void stall_us(u32 microseconds);
void wait_for_frames(void);  // let other threads run until frames arrive, where possible
void nic_restart_if_starved(void);  // before a resend: a receiver out of buffers is restarted
u32 nic_tx_sequence(void);  // frames handed to the NIC so far: the next frame sent has this sequence
int nic_frame_pending(u32 sequence);  // the NIC has not sent that frame yet
// Copies sector data into the caller's read buffer, which may be mapped
// read-only (the file-system cache is written only by DMA on real drives).
void copy_to_reader(void *destination, const void *source, u32 length);

void aoe_set_server(const NET_PEER *server);  // ask this one (its mac filled in) instead of everyone
int aoe_find(const char *name, AOE_TARGET *target, u32 timeout_ms);
int aoe_list(void (*found)(const AOE_TARGET *target, void *context), void *context, u32 timeout_ms);
extern u32 aoe_resends;
extern u32 aoe_strays, aoe_short;
extern u32 aoe_unsent;
// For finding what limits the speed, over all reads: request datagrams sent, round trips measured
// and their sum, reads done and the sum of their waits for the first answer, and the sum of
// requests in flight, taken at every answer.
extern u32 aoe_datagrams, aoe_round_trips, aoe_reads, aoe_answers;
extern u64 aoe_round_trip_us, aoe_first_answer_us, aoe_in_flight;
extern u32 aoe_window, aoe_window_min, aoe_window_max;  // requests allowed in flight: now, lowest, highest (aoe_read)
extern u32 aoe_most_tries, aoe_slowest_us;  // of the requests answered since cleared: most sends, longest from first send
extern u32 aoe_retry_us, aoe_retry_max_us;  // first-resend timer (follows the round trip): now, highest  // resends whose first request frame had not left the console
int aoe_read(const AOE_TARGET *target, u64 lba, u32 count, void *buffer);
