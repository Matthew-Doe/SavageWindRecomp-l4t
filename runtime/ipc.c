// IPC message parsing/serialization and session management.
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle.h"
#include "ipc.h"
#include "landfall_probe.h"

#ifdef __APPLE__
extern const ServiceDef __start_services[] __asm__("section$start$__DATA$__services");
extern const ServiceDef __stop_services[] __asm__("section$end$__DATA$__services");
#elif defined(__linux__)
extern const ServiceDef __start_services[], __stop_services[];  // (ELF: defined by the linker)
#else
// PE/COFF: .svc$a < .svc$m (entries, ipc.h) < .svc$z (the linker sorts by the text after '$')
__attribute__((section(".svc$a"), used)) static const ServiceDef __start_services[1];
__attribute__((section(".svc$z"), used)) static const ServiceDef __stop_services[1];
#endif

static void stub_handler(Service *s, IpcReq *req, IpcResp *resp) {
    if (landfall_graphics_active()) {
        LOG("[landfall] refused stub request on %s cmd %u\n", s->name, req->cmd);
        landfall_stop("refused stub request");
    }
    LOG("[ipc] STUB %s cmd %u (in %u bytes, x%d a%d b%d c%d) -> ok\n", s->name, req->cmd, req->data_size, req->nx,
        req->na, req->nb, req->nc);
    resp->result = 0;
    resp_size(resp, 0x40);  // zeroed outputs
}

Service *service_new(const char *name, ServiceHandler h, void *state) {
    Service *s = calloc(1, sizeof *s);
    s->name = strdup(name);
    s->handler = h;
    s->state = state;
    return s;
}

static const ServiceDef *find_service(const char *name) {
    const ServiceDef *start = __start_services, *stop = __stop_services;
    __asm__("" : "+r"(start), "+r"(stop));  // separate objects: keep the compiler from reasoning about them
    if (!name) return NULL;
    for (const ServiceDef *d = start; d < stop; d++)
        if (d->name && !strcmp(d->name, name)) return d;
    return NULL;
}

bool service_registered(const char *name) {
    return find_service(name) != NULL;
}

bool service_implemented(const Service *s) {
    return s && s->handler && s->handler != stub_handler;
}

Service *service_lookup(const char *name) {
    const ServiceDef *d = find_service(name);
    if (d) return service_new(name, d->handler, NULL);
    if (landfall_graphics_active()) {
        LOG("[landfall] refused stub service %s\n", name);
        landfall_stop("refused stub service");
    }
    LOG("[ipc] no HLE implementation for service '%s', using logging stub\n", name);
    return service_new(name, stub_handler, NULL);
}

void ipc_return_object(IpcResp *resp, Service *s) { resp->objects[resp->nobjects++] = s; }

// Guest threads send requests at the same time, with no kernel lock held (SendSyncRequest), and the clones of a domain
// session share its object table: the table's slots and the services' reference counts change under this lock. Two
// objects made at once could take the same free slot, and closing one then left the other "missing" (Steam Deck,
// Continue: the game's resource loading stopped on the failed request). Handlers run without it.
static pthread_mutex_t g_domain_lock = PTHREAD_MUTEX_INITIALIZER;

// LANDFALL_IPC_INVENTORY=1 prints one compact entry per distinct host-visible
// IPC request shape, plus up to LF_IPC_INVENTORY_VARIANTS argument variants.
// It is intended for short PC reference runs that collect the complete service
// inventory before changing Landfall's fail-closed allowlist. Argument values
// and descriptor sizes are deliberately kept out of the shape key: one RomFS
// read offset or file size must not consume a new table slot.
#define LF_IPC_INVENTORY_SLOTS 1024
#define LF_IPC_INVENTORY_VARIANTS 32
#define LF_IPC_INVENTORY_PAYLOAD 16
#define LF_IPC_INVENTORY_NAME 64

typedef struct {
    uint64_t hash;
    uint64_t variant_hash[LF_IPC_INVENTORY_VARIANTS];
    char session[LF_IPC_INVENTORY_NAME];
    char object[LF_IPC_INVENTORY_NAME];
    uint32_t id, type, cmd, data_size;
    uint8_t domain, nx, na, nb, nc, ncopy, nmove;
    uint8_t variants;
    bool variants_full;
} LfIpcInventoryKey;

static LfIpcInventoryKey lf_ipc_inventory[LF_IPC_INVENTORY_SLOTS];
static bool lf_ipc_inventory_used[LF_IPC_INVENTORY_SLOTS];
static unsigned lf_ipc_inventory_new_count;
static bool lf_ipc_inventory_full;
static pthread_mutex_t lf_ipc_inventory_lock = PTHREAD_MUTEX_INITIALIZER;

static bool ipc_inventory_enabled(void) {
    const char *value = getenv("LANDFALL_IPC_INVENTORY");
    return value && *value && strcmp(value, "0");
}

static void ipc_inventory_name(char out[LF_IPC_INVENTORY_NAME], const char *name) {
    snprintf(out, LF_IPC_INVENTORY_NAME, "%s", name ? name : "?");
}

static uint64_t ipc_inventory_hash_bytes(uint64_t hash, const void *data, size_t size) {
    const unsigned char *bytes = data;
    for (size_t i = 0; i < size && bytes; i++) {
        hash ^= bytes[i];
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}

static uint64_t ipc_inventory_hash_value(uint64_t hash, uint64_t value) {
    for (unsigned shift = 0; shift < 64; shift += 8) {
        hash ^= (value >> shift) & 0xffu;
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}

static uint64_t ipc_inventory_hash_text(uint64_t hash, const char *text) {
    return ipc_inventory_hash_bytes(hash, text, strlen(text) + 1);
}

static uint64_t ipc_inventory_shape_hash(const char *session, const char *object,
                                         const IpcReq *req, bool domain) {
    uint64_t hash = UINT64_C(14695981039346656037);
    hash = ipc_inventory_hash_text(hash, session);
    hash = ipc_inventory_hash_text(hash, object);
    hash = ipc_inventory_hash_value(hash, req->type);
    hash = ipc_inventory_hash_value(hash, req->cmd);
    hash = ipc_inventory_hash_value(hash, req->data_size);
    hash = ipc_inventory_hash_value(hash, domain ? 1 : 0);
    hash = ipc_inventory_hash_value(hash, (uint64_t)req->nx);
    hash = ipc_inventory_hash_value(hash, (uint64_t)req->na);
    hash = ipc_inventory_hash_value(hash, (uint64_t)req->nb);
    hash = ipc_inventory_hash_value(hash, (uint64_t)req->nc);
    hash = ipc_inventory_hash_value(hash, (uint64_t)req->ncopy);
    hash = ipc_inventory_hash_value(hash, (uint64_t)req->nmove);
    return hash ? hash : 1;
}

static uint64_t ipc_inventory_variant_hash(const IpcReq *req) {
    uint64_t hash = UINT64_C(14695981039346656037);
    hash = ipc_inventory_hash_bytes(hash, req->data, req->data_size);
    hash = ipc_inventory_hash_value(hash, req->data_size);
    const IpcBuf *groups[] = {req->x, req->a, req->b, req->c};
    const int counts[] = {req->nx, req->na, req->nb, req->nc};
    for (unsigned group = 0; group < 4; group++) {
        hash = ipc_inventory_hash_value(hash, group);
        hash = ipc_inventory_hash_value(hash, (uint64_t)counts[group]);
        for (int i = 0; i < counts[group] && i < 8; i++)
            hash = ipc_inventory_hash_value(hash, groups[group][i].size);
    }
    return hash ? hash : 1;
}

static void ipc_inventory_payload_text(char *out, size_t size, const IpcReq *req) {
    static const char hex[] = "0123456789abcdef";
    size_t at = 0;
    if (!out || !size) return;
    if (!req->data || !req->data_size) {
        snprintf(out, size, "-");
        return;
    }
    size_t bytes = req->data_size < LF_IPC_INVENTORY_PAYLOAD ? req->data_size : LF_IPC_INVENTORY_PAYLOAD;
    for (size_t i = 0; i < bytes && at + 2 < size; i++) {
        out[at++] = hex[req->data[i] >> 4];
        out[at++] = hex[req->data[i] & 0xf];
    }
    out[at] = 0;
}

static void ipc_inventory_sizes_text(char *out, size_t size, const IpcReq *req) {
    const IpcBuf *groups[] = {req->x, req->a, req->b, req->c};
    const int counts[] = {req->nx, req->na, req->nb, req->nc};
    static const char tags[] = "xabc";
    int at = 0;
    if (!out || !size) return;
    out[0] = 0;
    for (unsigned group = 0; group < 4; group++) {
        for (int i = 0; i < counts[group] && i < 8 && at < (int)size - 32; i++)
            at += snprintf(out + at, size - (size_t)at, " %c%d=%llx",
                           tags[group], i, (unsigned long long)groups[group][i].size);
        if (counts[group] > 8 && at < (int)size - 32)
            at += snprintf(out + at, size - (size_t)at, " %cN=%d", tags[group], counts[group]);
    }
}

static bool ipc_inventory_observe(const char *session, const char *object,
                                  const IpcReq *req, const uint32_t *msg, bool domain) {
    if (!ipc_inventory_enabled()) return false;
    LfIpcInventoryKey key = {0};
    ipc_inventory_name(key.session, session);
    ipc_inventory_name(key.object, object);
    key.type = req->type;
    key.cmd = req->cmd;
    key.data_size = req->data_size;
    key.domain = domain ? 1 : 0;
    key.nx = (uint8_t)req->nx;
    key.na = (uint8_t)req->na;
    key.nb = (uint8_t)req->nb;
    key.nc = (uint8_t)req->nc;
    key.ncopy = (uint8_t)req->ncopy;
    key.nmove = (uint8_t)req->nmove;
    key.hash = ipc_inventory_shape_hash(key.session, key.object, req, domain);
    uint64_t variant_hash = ipc_inventory_variant_hash(req);

    char payload[LF_IPC_INVENTORY_PAYLOAD * 2 + 1];
    char sizes[1024];
    ipc_inventory_payload_text(payload, sizeof payload, req);
    ipc_inventory_sizes_text(sizes, sizeof sizes, req);

    unsigned start = (unsigned)(key.hash % LF_IPC_INVENTORY_SLOTS);
    unsigned id = 0;
    bool first = false, variant = false, capped = false;
    pthread_mutex_lock(&lf_ipc_inventory_lock);
    for (unsigned probe = 0; probe < LF_IPC_INVENTORY_SLOTS; probe++) {
        unsigned slot = (start + probe) % LF_IPC_INVENTORY_SLOTS;
        if (!lf_ipc_inventory_used[slot]) {
            lf_ipc_inventory_used[slot] = true;
            lf_ipc_inventory_new_count++;
            key.id = lf_ipc_inventory_new_count;
            key.variant_hash[0] = variant_hash;
            key.variants = 1;
            lf_ipc_inventory[slot] = key;
            id = key.id;
            first = true;
            pthread_mutex_unlock(&lf_ipc_inventory_lock);
            goto emit;
        }
        LfIpcInventoryKey *old = &lf_ipc_inventory[slot];
        if (old->hash == key.hash && old->type == key.type && old->cmd == key.cmd &&
            old->data_size == key.data_size &&
            old->domain == key.domain && old->nx == key.nx && old->na == key.na &&
            old->nb == key.nb && old->nc == key.nc && old->ncopy == key.ncopy &&
            old->nmove == key.nmove &&
            !strcmp(old->session, key.session) && !strcmp(old->object, key.object)) {
            id = old->id;
            for (unsigned i = 0; i < old->variants; i++) {
                if (old->variant_hash[i] == variant_hash) {
                    pthread_mutex_unlock(&lf_ipc_inventory_lock);
                    return false;
                }
            }
            if (old->variants >= LF_IPC_INVENTORY_VARIANTS) {
                if (!old->variants_full) {
                    old->variants_full = true;
                    capped = true;
                }
                pthread_mutex_unlock(&lf_ipc_inventory_lock);
                if (capped)
                    LOG("[ipc-inventory] #%u variants-full cap=%u\n", id, LF_IPC_INVENTORY_VARIANTS);
                return false;
            }
            old->variant_hash[old->variants++] = variant_hash;
            variant = true;
            pthread_mutex_unlock(&lf_ipc_inventory_lock);
            goto emit;
        }
    }
    if (!lf_ipc_inventory_full) {
        lf_ipc_inventory_full = true;
        LOG("[ipc-inventory] full slots=%u; raise LF_IPC_INVENTORY_SLOTS\n",
            LF_IPC_INVENTORY_SLOTS);
    }
    pthread_mutex_unlock(&lf_ipc_inventory_lock);
    return false;

emit:;
    char full_hash[32] = "";
    if (req->data_size > LF_IPC_INVENTORY_PAYLOAD)
        snprintf(full_hash, sizeof full_hash, " hash=%016llx", (unsigned long long)variant_hash);
    if (first) {
        char line[2048], raw[2048];
        snprintf(line, sizeof line,
            "[ipc-inventory] #%u service=%s object=%s type=%x domain=%u cmd=%u data=%u "
            "copy=%u move=%u nx=%u na=%u nb=%u nc=%u payload=%s%s%s",
            id, key.session, key.object, key.type, key.domain, key.cmd, key.data_size,
            key.ncopy, key.nmove, key.nx, key.na, key.nb, key.nc, payload, full_hash, sizes);
        LOG("%s\n", line);
        int raw_at = snprintf(raw, sizeof raw, "[ipc-inventory] #%u raw service=%s object=%s",
                              id, key.session, key.object);
        for (unsigned i = 0; i < 32 && raw_at < (int)sizeof raw - 12; i++)
            raw_at += snprintf(raw + raw_at, sizeof raw - (size_t)raw_at, " %08x",
                               msg ? msg[i] : 0);
        if (raw_at < (int)sizeof raw) LOG("%s\n", raw);
    } else if (variant) {
        char line[2048];
        snprintf(line, sizeof line, "[ipc-inventory] #%u variant payload=%s%s%s",
                 id, payload, full_hash, sizes);
        LOG("%s\n", line);
    }
    return true;
}

bool ipc_domain_service_is(const KSession *session, uint32_t id, const char *name) {
    if (!session || id >= 256) return false;
    pthread_mutex_lock(&g_domain_lock);
    const Service *s = session->domain ? session->domain->objs[id] : NULL;
    bool matches = s && s->handler && !strcmp(s->name, name);
    pthread_mutex_unlock(&g_domain_lock);
    return matches;
}

static uint32_t session_new(Service *s) {
    KSession *k = calloc(1, sizeof *k);
    k->obj.type = KOBJ_SESSION;
    k->svc = s;
    pthread_mutex_lock(&g_domain_lock);
    s->refs++;
    pthread_mutex_unlock(&g_domain_lock);
    return kernel_new_handle(&k->obj);
}

// (caller holds g_domain_lock) -> the service to close once the lock is released (its last holder went), or NULL
static Service *service_release(Service *s) {
    return s && --s->refs == 0 && s->on_close ? s : NULL;
}

uint32_t ipc_connect_named_port(const char *name) {
    if (!strcmp(name, "sm:")) return session_new(service_lookup("sm:"));
    LOG("[ipc] ConnectToNamedPort('%s') unsupported\n", name);
    return 0;
}

// ------------------------------------------------------------------ sm:
SERVICE("sm:", sm_handler) {
    (void)s;
    switch (req->cmd) {
    case 0:  // RegisterClient
        break;
    case 1: {  // GetServiceHandle(name)
        char name[9] = {0};
        if (landfall_graphics_active() && req->data_size < 8) {
            LOG("[ipc] truncated GetService request\n");
            landfall_stop("truncated GetService request");
        }
        memcpy(name, req->data, 8);
        LOG("[sm] GetService %s\n", name);
        if (landfall_graphics_active() && !strcmp(name, "nvdrv")) {
            ipc_return_object(resp, landfall_open_nvdrv(req->data, req->data_size));
        } else {
            ipc_return_object(resp, service_lookup(name));
        }
        break;
    }
    default:
        LOG("[sm] unknown cmd %u\n", req->cmd);
    }
}

// ------------------------------------------------------------------ message codec
static uint64_t buf_addr(const uint32_t *w) {
    return w[1] | ((uint64_t)(w[2] >> 28) << 32) | ((uint64_t)((w[2] >> 2) & 7) << 36);
}

// TIPC (sm: and a few other system services since 12.0.0) replies with the same HIPC header type as
// the request, the handles in the special header, and raw words holding the result followed by the
// outputs: no SFCO header, no 16-byte alignment and no domains.
static int tipc_write_response(uint32_t *msg, uint32_t type, IpcResp *resp) {
    for (int i = 0; i < resp->nobjects; i++) resp->move_handles[resp->nmove++] = session_new(resp->objects[i]);
    memset(msg, 0, 0x100);
    int has_handles = resp->ncopy || resp->nmove;
    uint32_t words = 1 + (resp->data_size + 3) / 4;
    msg[0] = type;
    msg[1] = words | (has_handles ? 0x80000000u : 0);
    uint32_t *q = msg + 2;
    if (has_handles) {
        *q++ = (resp->ncopy << 1) | (resp->nmove << 5);
        for (int i = 0; i < resp->ncopy; i++) *q++ = resp->copy_handles[i];
        for (int i = 0; i < resp->nmove; i++) *q++ = resp->move_handles[i];
    }
    *q++ = resp->result;
    memcpy(q, resp->data, resp->data_size);
    return 0;
}

int ipc_handle_request(Cpu *c, uint32_t handle) {
    KObject *o = handle_get(handle);
    if (!o || o->type != KOBJ_SESSION) {
        LOG("[ipc] SendSyncRequest on bad handle %x\n", handle);
        return 0xE401;
    }
    KSession *sess = (KSession *)o;
    uint32_t *msg = (uint32_t *)(uintptr_t)c->tpidrro;
    IpcReq req = {0};
    IpcResp resp = {0};
    req.type = msg[0] & 0xFFFF;
    int nx = (msg[0] >> 16) & 0xF, na = (msg[0] >> 20) & 0xF, nb = (msg[0] >> 24) & 0xF;
    uint32_t raw_words = msg[1] & 0x3FF;
    uint32_t cflags = (msg[1] >> 10) & 0xF;
    uint32_t *p = msg + 2;
    if (msg[1] & 0x80000000u) {
        uint32_t hd = *p++;
        if (hd & 1) { req.pid = p[0] | ((uint64_t)p[1] << 32); p += 2; }
        req.ncopy = (hd >> 1) & 0xF;
        req.nmove = (hd >> 5) & 0xF;
        for (int i = 0; i < req.ncopy; i++) req.copy_handles[i] = *p++;
        for (int i = 0; i < req.nmove; i++) req.move_handles[i] = *p++;
    }
    for (int i = 0; i < nx; i++, p += 2) {
        req.x[i].addr = p[1] | ((uint64_t)((p[0] >> 12) & 0xF) << 32) | ((uint64_t)((p[0] >> 6) & 0x7) << 36);
        req.x[i].size = p[0] >> 16;
    }
    req.nx = nx;
    for (int i = 0; i < na; i++, p += 3) {
        req.a[i].size = p[0] | ((uint64_t)((p[2] >> 24) & 0xF) << 32);
        req.a[i].addr = buf_addr(p);
    }
    req.na = na;
    for (int i = 0; i < nb; i++, p += 3) {
        req.b[i].size = p[0] | ((uint64_t)((p[2] >> 24) & 0xF) << 32);
        req.b[i].addr = buf_addr(p);
    }
    req.nb = nb;
    uint32_t *raw = p;
    // raw data is aligned to 16 bytes relative to the message start
    uint32_t *aligned = (uint32_t *)(((uintptr_t)raw + 15) & ~(uintptr_t)15);
    if (cflags >= 2) {
        uint32_t *cdesc = raw + raw_words;
        int ncd = cflags == 2 ? 1 : (int)cflags - 2;
        for (int i = 0; i < ncd; i++) {
            req.c[i].addr = cdesc[2 * i] | ((uint64_t)(cdesc[2 * i + 1] & 0xFFFF) << 32);
            req.c[i].size = cdesc[2 * i + 1] >> 16;
        }
        req.nc = ncd;
    }

    if (req.type == 2 || req.type == 15) {  // close (CMIF / TIPC)
        LOG("[ipc] close session %s (handle %x)\n", sess->svc->name, handle);
        if (!sess->domain) {  // (a domain's objects stay: closed one by one)
            pthread_mutex_lock(&g_domain_lock);
            Service *last = service_release(sess->svc);
            pthread_mutex_unlock(&g_domain_lock);
            if (last) last->on_close(last);
        }
        return 0;
    }
    if (req.type >= 16) {  // TIPC: the command is in the type, the raw words are the arguments
        req.cmd = req.type - 16;
        req.data = (const uint8_t *)raw;
        req.data_size = raw_words * 4;
        ipc_inventory_observe(sess->svc->name, sess->svc->name, &req, msg, false);
        sess->svc->handler(sess->svc, &req, &resp);
        return tipc_write_response(msg, req.type, &resp);
    }
    uint8_t *payload = (uint8_t *)aligned;
    bool dom = false;  // response is domain-wrapped
    uint32_t payload_size = raw_words * 4 > 32 ? raw_words * 4 - 32 : 0;
    if (req.type == 4 || req.type == 6) {
        if (sess->domain) {
            dom = true;
            uint8_t dcmd = payload[0];
            uint8_t nin = payload[1];
            uint16_t dsize = *(uint16_t *)(payload + 2);
            payload_size = dsize >= 16 ? dsize - 16 : 0;
            req.domain_obj = *(uint32_t *)(payload + 4);
            if (dcmd == 2) {  // close object
                if (req.domain_obj < 256) {
                    pthread_mutex_lock(&g_domain_lock);
                    Service *o = sess->domain->objs[req.domain_obj];
                    sess->domain->objs[req.domain_obj] = NULL;
                    Service *last = service_release(o);
                    pthread_mutex_unlock(&g_domain_lock);
                    if (last) last->on_close(last);
                }
                goto write_response;
            }
            req.ndomain_in = nin;
            for (int i = 0; i < nin; i++) req.domain_in_objs[i] = *(uint32_t *)(payload + 16 + dsize + 4 * i);
            payload += 16;
        }
        if (memcmp(payload, "SFCI", 4)) {
            LOG("[ipc] bad SFCI magic on %s (domain=%d):", sess->svc->name, sess->domain != NULL);
            for (int i = 0; i < 24; i++) LOG(" %08x", msg[i]);
            LOG("\n");
        }
        req.cmd = *(uint32_t *)(payload + 8);
        req.data = payload + 16;
        req.data_size = payload_size;
        Service *target = sess->svc;
        char object_name[LF_IPC_INVENTORY_NAME];
        ipc_inventory_name(object_name, sess->svc->name);
        if (sess->domain) {
            pthread_mutex_lock(&g_domain_lock);
            target = req.domain_obj < 256 ? sess->domain->objs[req.domain_obj] : NULL;
            if (target) ipc_inventory_name(object_name, target->name);
            pthread_mutex_unlock(&g_domain_lock);
            if (!target) {
                LOG("[ipc] domain object %u missing on %s (cmd %u)\n", req.domain_obj, sess->svc->name, req.cmd);
                return 0xE401;
            }
        }
        ipc_inventory_observe(sess->svc->name, object_name, &req, msg, dom);
        target->handler(target, &req, &resp);
    } else if (req.type == 5 || req.type == 7) {  // control
        req.cmd = *(uint32_t *)(payload + 8);
        ipc_inventory_observe(sess->svc->name, sess->svc->name, &req, msg, false);
        LOG("[ipc] control %u on %s (handle %x)\n", req.cmd, sess->svc->name, handle);
        switch (req.cmd) {
        case 0:  // ConvertCurrentObjectToDomain
            sess->domain = calloc(1, sizeof(Domain));
            sess->domain->objs[1] = sess->svc;
            resp_size(&resp, 4);
            *(uint32_t *)resp.data = 1;
            break;
        case 2: case 4: {  // CloneCurrentObject(Ex)
            uint32_t h = session_new(sess->svc);
            ((KSession *)handle_get(h))->domain = sess->domain;
            resp.move_handles[resp.nmove++] = h;
            break;
        }
        case 3:  // QueryPointerBufferSize
            *(uint16_t *)resp.data = 0x8000;
            resp_size(&resp, 4);
            break;
        default:
            LOG("[ipc] control cmd %u\n", req.cmd);
        }
    } else {
        LOG("[ipc] message type %u\n", req.type);
    }

write_response:;
    // returned objects: domain objects or new sessions
    uint32_t domain_out[8];
    int ndomain_out = 0;
    for (int i = 0; i < resp.nobjects; i++) {
        if (dom) {
            pthread_mutex_lock(&g_domain_lock);
            int id = 1;
            while (id < 256 && sess->domain->objs[id]) id++;
            if (id == 256) FATAL("[ipc] domain of %s full (256 objects)\n", sess->svc->name);
            sess->domain->objs[id] = resp.objects[i];
            resp.objects[i]->refs++;
            pthread_mutex_unlock(&g_domain_lock);
            domain_out[ndomain_out++] = id;
        } else {
            resp.move_handles[resp.nmove++] = session_new(resp.objects[i]);
        }
    }
    memset(msg, 0, 0x100);
    uint32_t *w = msg;
    int has_handles = resp.ncopy || resp.nmove;
    uint32_t payload_words = 4 + (resp.data_size + 3) / 4;   // SFCO header + data
    if (dom) payload_words += 4 + ndomain_out;
    uint32_t raw_size = payload_words + 4;  // + alignment padding
    w[0] = 0;  // type 0 response
    w[1] = raw_size | (has_handles ? 0x80000000u : 0);
    uint32_t *q = w + 2;
    if (has_handles) {
        *q++ = (resp.ncopy << 1) | (resp.nmove << 5);
        for (int i = 0; i < resp.ncopy; i++) *q++ = resp.copy_handles[i];
        for (int i = 0; i < resp.nmove; i++) *q++ = resp.move_handles[i];
    }
    uint32_t *out = (uint32_t *)(((uintptr_t)q + 15) & ~(uintptr_t)15);
    if (dom) {
        out[0] = ndomain_out;
        out += 4;
    }
    memcpy(out, "SFCO", 4);
    out[1] = 0;
    out[2] = resp.result;
    out[3] = 0;
    memcpy(out + 4, resp.data, resp.data_size);
    if (dom)
        for (int i = 0; i < ndomain_out; i++) out[4 + (resp.data_size + 3) / 4 + i] = domain_out[i];
    return 0;
}
