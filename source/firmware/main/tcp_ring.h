#ifndef TCP_RING_H
#define TCP_RING_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Callers serialize metadata access. Payload ownership runs from reserve to
 * release; publish only after all writes finish. No per-packet allocation. */
typedef enum { TCP_RING_FREE, TCP_RING_RESERVED, TCP_RING_QUEUED,
               TCP_RING_DONE } tcp_ring_state;
typedef struct {
    size_t offset, length;
    tcp_ring_state state;
} tcp_ring_record;
typedef struct {
    size_t capacity, read_pos, write_pos, used_bytes;
    size_t head, count, record_capacity;
    tcp_ring_record *records;
} tcp_ring;

static inline tcp_ring_record *tcp_ring_find(tcp_ring *ring, size_t offset)
{
    for (size_t n = 0; n < ring->count; ++n) {
        tcp_ring_record *r = &ring->records[(ring->head + n) % ring->record_capacity];
        if (r->offset == offset) return r;
    }
    return NULL;
}

static inline bool tcp_ring_reserve(tcp_ring *ring, size_t length, size_t *offset)
{
    if (!length || length > ring->capacity - ring->used_bytes ||
        ring->count == ring->record_capacity) return false;
    tcp_ring_record *r = &ring->records[(ring->head + ring->count) % ring->record_capacity];
    *r = (tcp_ring_record){ring->write_pos, length, TCP_RING_RESERVED};
    *offset = r->offset;
    ring->write_pos = (ring->write_pos + length) % ring->capacity;
    ring->used_bytes += length;
    ++ring->count;
    return true;
}

static inline void tcp_ring_release(tcp_ring *ring, size_t offset)
{
    tcp_ring_record *r = tcp_ring_find(ring, offset);
    if (!r || r->state == TCP_RING_DONE) return;
    r->state = TCP_RING_DONE;
    while (ring->count && ring->records[ring->head].state == TCP_RING_DONE) {
        r = &ring->records[ring->head];
        ring->read_pos = (r->offset + r->length) % ring->capacity;
        ring->used_bytes -= r->length;
        r->state = TCP_RING_FREE;
        ring->head = (ring->head + 1) % ring->record_capacity;
        --ring->count;
    }
}
#endif
