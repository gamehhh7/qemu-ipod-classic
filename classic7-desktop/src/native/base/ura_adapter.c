/* ura_adapter.c �?request-lifecycle adapter core. See ura_adapter.h. */
#include "ura_adapter.h"

#include <stdlib.h>
#include <string.h>

#define URA_MAX_SESSIONS 4
#define URA_MAX_REQUESTS 128 /* >= framing MAX_PENDING(64) */
#define URA_MAX_SETUP_ATTEMPTS 16u

typedef enum {
    URA_REQ_NEW = 0,        /* SUBMIT accepted, no guest side effect yet */
    URA_REQ_SETUP_RETRY,    /* setup_event transiently rejected; pump re-attempts */
    URA_REQ_SETUP_SENT,     /* SETUP accepted; waiting for guest to arm IN EP0 */
    URA_REQ_STATUS_WAIT,    /* SETUP accepted; no-data control awaiting status */
    URA_REQ_IN_STAGED,      /* in_begin STAGED; bytes held by the internal stage */
    URA_REQ_STATUS_PENDING, /* zero-payload intent only; never a success final */
    URA_REQ_RAW_WAIT_SETUP, /* only an actual raw SETUP token may deliver */
    URA_REQ_TERMINAL        /* final result recorded exactly once */
} ura_req_state_t;

typedef struct {
    int used;
    int final_emitted;
    uint32_t seq;
    uint8_t direction, endpoint;
    uint32_t length;
    uint8_t setup[8];
    ura_req_state_t state;
    int32_t final_status;
    ura_stamp_t stamp;
    int stamp_live;
    bool token_driven; /* deferred ingress; pump never delivers/retries SETUP */
    uint32_t staged_len;
    uint32_t setup_attempts, begin_attempts;
    uint64_t setup_epoch; /* device epoch of this request's accepted SETUP */
} ura_request_t;

struct ura_session {
    int in_use;
    int ever_used; /* tombstone: stale handles must never revive */
    uint64_t session_id, devid;
    const ura_backend_ops_t *ops;
    void *dev;
    ura_request_t req[URA_MAX_REQUESTS];
    ura_stats_t stats;
};

struct ura_adapter {
    ura_session_t sess[URA_MAX_SESSIONS];
};

/* ---------------------------------------------------------------- helpers */

static ura_request_t *req_find(ura_session_t *s, uint32_t seq)
{
    for (unsigned i = 0; i < URA_MAX_REQUESTS; i++) {
        if (s->req[i].used && s->req[i].seq == seq) {
            return &s->req[i];
        }
    }
    return NULL;
}

static ura_request_t *req_alloc(ura_session_t *s, uint32_t seq)
{
    if (req_find(s, seq)) {
        return NULL;
    } /* dup defense, incl. terminal */
    for (unsigned i = 0; i < URA_MAX_REQUESTS; i++) {
        if (!s->req[i].used) {
            memset(&s->req[i], 0, sizeof(s->req[i]));
            s->req[i].used = 1;
            s->req[i].seq = seq;
            return &s->req[i];
        }
    }
    return NULL;
}

/* The only terminal transition. Exactly-once by guard. */
static int req_finalize(ura_request_t *r, int32_t status, uint64_t *bucket, ura_final_t *out)
{
    if (r->state == URA_REQ_TERMINAL) {
        return URA_ERR_LATE;
    }
    r->state = URA_REQ_TERMINAL;
    r->final_status = status;
    if (bucket) {
        (*bucket)++;
    }
    if (out) {
        r->final_emitted = 1;
        out->has_final = 1;
        out->seq = r->seq;
        out->status = status;
    }
    return URA_OK;
}

static int sess_check(ura_session_t *sess)
{
    return (sess && sess->in_use) ? URA_OK : URA_ERR_SESSION_GONE;
}

/* Stamp kind is the request state, never the numerically overlapping result
 * enum. All cancellation and context aborts precede finalization/unref. */
static void req_cancel_stamp(ura_session_t *s, ura_request_t *r)
{
    int rc;
    if (!r->stamp_live) {
        return;
    }
    if (r->state == URA_REQ_STATUS_PENDING) {
        rc = s->ops->status_in_cancel(s->dev, &r->stamp);
        if (rc == URA_ZLP_CANCELLED) {
            s->stats.status_cancels_ok++;
        } else {
            s->stats.status_cancels_stale++;
        }
    } else if (r->state == URA_REQ_IN_STAGED) {
        rc = s->ops->in_cancel(s->dev, &r->stamp);
        if (rc == URA_IN_CANCELLED) {
            s->stats.cancels_ok++;
        } else {
            s->stats.cancels_stale++;
        }
    }
    r->stamp_live = 0;
}
static void req_abort_context(ura_session_t *s, ura_request_t *r)
{
    req_cancel_stamp(s, r);
    if (r->setup_epoch) {
        /* Old superseded requests cannot clear a newer accepted SETUP. */
        (void)s->ops->ep0_abort_epoch(s->dev, r->setup_epoch);
    }
}

/* Finalize every non-terminal request after cancelling staged stamps.
 * Used by reset/disconnect (ECONNRESET) and detach (ENODEV). */
static int sess_drain(ura_session_t *s, int32_t status, uint64_t *bucket, int *finalized)
{
    int n = 0;
    for (unsigned i = 0; i < URA_MAX_REQUESTS; i++) {
        ura_request_t *r = &s->req[i];
        if (!r->used || r->state == URA_REQ_TERMINAL) {
            continue;
        }
        req_abort_context(s, r);
        req_finalize(r, status, bucket, NULL);
        n++;
    }
    if (finalized) {
        *finalized = n;
    }
    return URA_OK;
}

/* Deliver SETUP for one request; records state transition. Returns URA_OK if
 * accepted, 1 if transiently rejected, URA_ERR_* only for backend misuse. */
static int req_deliver_setup(ura_session_t *s, ura_request_t *r)
{
    int rc;
    s->stats.setup_attempts++;
    r->setup_attempts++;
    rc = s->ops->setup_event(s->dev, r->setup);
    if (rc == URA_SETUP_OK) {
        s->stats.setup_ok++;
        /* A newly accepted SETUP also supersedes earlier SETUP_SENT requests,
         * so none can begin from the new transfer's register programming. */
        for (unsigned i = 0; i < URA_MAX_REQUESTS; i++) {
            ura_request_t *old = &s->req[i];
            if (old == r || !old->used || old->state == URA_REQ_TERMINAL ||
                old->state == URA_REQ_NEW || old->state == URA_REQ_SETUP_RETRY ||
                old->state == URA_REQ_RAW_WAIT_SETUP) {
                continue;
            }
            if (old->stamp_live) {
                s->stats.probes_superseded++;
            }
            req_abort_context(s, old);
            req_finalize(old, URA_USB_ECONNRESET, NULL, NULL);
        }
        /* Carry this request's SETUP identity: the device epoch assigned to
         * the SETUP just accepted. 0 means the backend accepted a SETUP
         * without a provable epoch (contract violation): the request can
         * never authorize a staged read, so it fails closed here. */
        r->setup_epoch = s->ops->setup_epoch(s->dev);
        if (!r->setup_epoch) {
            req_finalize(r, URA_USB_EPROTO, NULL, NULL);
            return URA_OK;
        }
        /* A SETUP never completes a URB: accepted ingress only starts the
         * guest-side phases. */
        r->state = (r->direction == 1 && r->length > 0) ? URA_REQ_SETUP_SENT : URA_REQ_STATUS_WAIT;
        return URA_OK;
    }
    /* Every non-OK result is a guest-controller state that may change later
     * (vbus, arming, pending STUP...); keep pending and re-attempt. */
    r->state = r->token_driven ? URA_REQ_RAW_WAIT_SETUP : URA_REQ_SETUP_RETRY;
    return 1;
}

/* Attempt in_begin once for a SETUP-accepted control-IN request, gated by
 * the arming provenance:
 *   1. the device's currently accepted SETUP must still be this request's
 *      SETUP (epoch identity). A mismatch means this request's transfer
 *      context was replaced or destroyed (e.g. an ingress path outside this
 *      session, or a line event the backend did not forward): the request
 *      may never borrow another transfer's arm, so it is finalized.
 *   2. a valid IN0 enable act strictly after that SETUP must exist. Holding
 *      while firmware has not re-armed is the normal steady state.
 * The device independently enforces the same rule at in_begin (candidate
 * patch 0002 returns NO_ARM), so the adapter check cannot become the only
 * gate. A BAD_MODE attempt still burns one monotonic device counter id
 * (harmless, 64-bit, never reused); NO_ARM and provenance holds do not. */
static void req_attempt_begin(ura_session_t *s, ura_request_t *r)
{
    uint8_t scratch[URA_IN_STAGE_MAX];
    uint32_t cap = s->ops->in_stage_cap(s->dev);
    uint64_t dev_setup, arm;
    int rc;
    if (cap > URA_IN_STAGE_MAX) {
        cap = URA_IN_STAGE_MAX;
    }
    dev_setup = s->ops->setup_epoch(s->dev);
    if (!dev_setup || dev_setup != r->setup_epoch) {
        s->stats.epoch_mismatch++;
        req_finalize(r, URA_USB_ECONNRESET, NULL, NULL);
        return;
    }
    arm = s->ops->in_arm_epoch(s->dev);
    if (!arm || arm <= r->setup_epoch) {
        s->stats.arm_holds++;
        return;
    }
    s->stats.begin_attempts++;
    r->begin_attempts++;
    rc = s->ops->in_begin(s->dev, scratch, cap, &r->stamp);
    if (rc == URA_IN_STAGED) {
        r->staged_len = s->ops->in_staged_len(s->dev);
        r->stamp_live = 1;
        r->state = URA_REQ_IN_STAGED;
        s->stats.begin_staged++;
        if (r->staged_len != r->length) {
            s->stats.staged_len_mismatch++;
        }
        if (!r->staged_len || r->staged_len > r->length || r->staged_len > URA_IN_STAGE_MAX) {
            req_abort_context(s, r);
            req_finalize(r, URA_USB_EPROTO, NULL, NULL);
        }
        /* Bytes stay staged in the device; this is NOT completion. */
    } else if (rc == URA_IN_BAD_MODE || rc == URA_IN_NO_ARM) {
        /* BAD_MODE = registers not in the supported arm configuration;
         * NO_ARM = device-side provenance backstop refused the begin.
         * Both mean the guest has not armed IN EP0 for this request in a
         * way this adapter may read: hold, retry next pump. */
        r->stamp_live = 0;
        if (rc == URA_IN_NO_ARM) {
            s->stats.arm_holds++;
        }
    } else {
        /* Any other internal refusal with a live URB: keep pending and do
         * not fabricate either success or failure; visible via stats. */
        r->stamp_live = 0;
    }
}

/* Probe a staged transaction by re-reading it (read-only at the device):
 * RETRIED means still live; any correlation/generation failure means the
 * transaction was invalidated (superseded/aborted) and the URB is finalized. */
static void req_probe_staged(ura_session_t *s, ura_request_t *r)
{
    uint8_t scratch[URA_IN_STAGE_MAX];
    int rc = s->ops->in_retry(s->dev, &r->stamp, scratch, sizeof(scratch));
    if (rc == URA_IN_RETRIED) {
        s->stats.retries_ok++;
        return;
    }
    req_abort_context(s, r);
    s->stats.probes_superseded++;
    req_finalize(r, URA_USB_ECONNRESET, NULL, NULL);
}

/* Dedicated no-data OUT status intent, not the data-IN zero-length path. */
static void req_attempt_status(ura_session_t *s, ura_request_t *r)
{
    uint64_t epoch, arm;
    int rc;
    if (r->direction != 0 || r->length != 0 || r->endpoint != 0) {
        return; /* IN/no-data remains unsupported/pending, no invented route. */
    }
    epoch = s->ops->setup_epoch(s->dev);
    if (!epoch || epoch != r->setup_epoch) {
        s->stats.epoch_mismatch++;
        req_abort_context(s, r);
        req_finalize(r, URA_USB_ECONNRESET, NULL, NULL);
        return;
    }
    arm = s->ops->in_arm_epoch(s->dev);
    if (!arm || arm <= epoch) {
        s->stats.arm_holds++;
        return;
    }
    s->stats.status_begin_attempts++;
    rc = s->ops->status_in_begin(s->dev, &r->stamp);
    if (rc == URA_ZLP_PENDING) {
        r->stamp_live = 1;
        r->state = URA_REQ_STATUS_PENDING;
        s->stats.status_pending++;
    }
    /* Any refusal remains pending, with no fabricated completion/failure. */
}
static void req_probe_status(ura_session_t *s, ura_request_t *r)
{
    int rc = s->ops->status_in_retry(s->dev, &r->stamp);
    if (rc == URA_ZLP_RETRIED) {
        s->stats.status_retries_ok++;
        return;
    }
    req_abort_context(s, r);
    s->stats.probes_superseded++;
    req_finalize(r, URA_USB_ECONNRESET, NULL, NULL);
}

/* ------------------------------------------------------------------ setup */

ura_adapter_t *ura_adapter_create(void)
{
    return (ura_adapter_t *)calloc(1, sizeof(ura_adapter_t));
}

void ura_adapter_destroy(ura_adapter_t *a)
{
    if (!a) {
        return;
    }
    for (unsigned i = 0; i < URA_MAX_SESSIONS; i++) {
        if (a->sess[i].in_use) {
            (void)ura_detach(&a->sess[i]);
        }
    }
    free(a);
}

ura_session_t *ura_attach(ura_adapter_t *a, uint64_t session_id, uint64_t devid,
                          const ura_backend_ops_t *ops, void *dev)
{
    if (!a || !ops || !dev || !ops->in_begin || !ops->in_retry || !ops->in_cancel ||
        !ops->in_finish || !ops->setup_event || !ops->in_staged_len || !ops->in_stage_cap ||
        !ops->ref || !ops->unref || !ops->setup_epoch || !ops->in_arm_epoch ||
        !ops->status_in_begin || !ops->status_in_retry || !ops->status_in_cancel ||
        !ops->ep0_abort_epoch) {
        return NULL;
    }
    for (unsigned i = 0; i < URA_MAX_SESSIONS; i++) {
        if (a->sess[i].in_use && a->sess[i].dev == dev) {
            return NULL; /* IMPORT exclusivity: one session per device */
        }
    }
    for (unsigned i = 0; i < URA_MAX_SESSIONS; i++) {
        ura_session_t *s = &a->sess[i];
        if (!s->ever_used) {
            memset(s, 0, sizeof(*s));
            s->in_use = 1;
            s->ever_used = 1;
            s->session_id = session_id;
            s->devid = devid;
            s->ops = ops;
            s->dev = dev;
            ops->ref(dev);
            return s;
        }
    }
    return NULL;
}

int ura_detach(ura_session_t *sess)
{
    int n = 0;
    if (sess_check(sess) != URA_OK) {
        return URA_ERR_SESSION_GONE;
    }
    sess_drain(sess, URA_USB_ENODEV, &sess->stats.finalize_detach, &n);
    sess->ops->unref(sess->dev); /* stamp-cancel-then-unref ordering */
    sess->in_use = 0;
    return n;
}

int ura_poll_final(ura_session_t *sess, ura_final_t *out)
{
    if (!out) {
        return URA_ERR_ARG;
    }
    memset(out, 0, sizeof(*out));
    /* Detached tombstones remain readable until adapter destruction. */
    if (!sess || !sess->ever_used) {
        return URA_ERR_SESSION_GONE;
    }
    for (unsigned i = 0; i < URA_MAX_REQUESTS; i++) {
        ura_request_t *r = &sess->req[i];
        if (r->used && r->state == URA_REQ_TERMINAL && !r->final_emitted) {
            r->final_emitted = 1;
            out->has_final = 1;
            out->seq = r->seq;
            out->status = r->final_status;
            break;
        }
    }
    return URA_OK;
}

/* ----------------------------------------------------------------- submit */

static int ura_submit_common(ura_session_t *sess, const ura_wire_submit_t *sub, ura_final_t *out,
                             bool token_driven)
{
    ura_request_t *r;
    unsigned wlength;

    if (out) {
        memset(out, 0, sizeof(*out));
    }
    if (sess_check(sess) != URA_OK) {
        return URA_ERR_SESSION_GONE;
    }
    if (!sub) {
        return URA_ERR_ARG;
    }
    sess->stats.submits++;

    if (req_find(sess, sub->seq)) {
        sess->stats.rejects_dup++;
        return URA_ERR_SEQ_DUP;
    }
    if (sub->flags) {
        r = req_alloc(sess, sub->seq);
        if (!r) {
            return URA_ERR_TABLE_FULL;
        }
        return req_finalize(r, URA_USB_EOPNOTSUPP, NULL, out);
    }

    if (sub->devid != (uint32_t)sess->devid) {
        sess->stats.rejects_devid++;
        r = req_alloc(sess, sub->seq);
        if (!r) {
            return URA_ERR_TABLE_FULL;
        }
        return req_finalize(r, URA_USB_EPROTO, NULL, out);
    }
    /* Structural pre-delivery rejects: no guest side effect must precede
     * a decision the guest cannot influence. */
    if (sub->endpoint != 0) {
        sess->stats.rejects_ep++;
        r = req_alloc(sess, sub->seq);
        if (!r) {
            return URA_ERR_TABLE_FULL;
        }
        return req_finalize(r, URA_USB_EOPNOTSUPP, NULL, out);
    }
    if (sub->direction != ((sub->setup[0] >> 7) & 1)) {
        sess->stats.rejects_dir++;
        r = req_alloc(sess, sub->seq);
        if (!r) {
            return URA_ERR_TABLE_FULL;
        }
        return req_finalize(r, URA_USB_EPROTO, NULL, out);
    }
    wlength = (unsigned)sub->setup[6] | ((unsigned)sub->setup[7] << 8);
    if (sub->length != wlength) {
        sess->stats.rejects_len_match++;
        r = req_alloc(sess, sub->seq);
        if (!r) {
            return URA_ERR_TABLE_FULL;
        }
        return req_finalize(r, URA_USB_EPROTO, NULL, out);
    }
    if (sub->direction == 0 && sub->length > 0) {
        /* Control-OUT data stage: the internal model has no OUT data
         * transaction path (only the 8-byte SETUP buffer). Reject before
         * SETUP delivery so the guest never sees a half-open transfer. */
        sess->stats.rejects_out_data++;
        r = req_alloc(sess, sub->seq);
        if (!r) {
            return URA_ERR_TABLE_FULL;
        }
        return req_finalize(r, URA_USB_EOPNOTSUPP, NULL, out);
    }
    if (sub->direction == 1 && sub->length > 0) {
        uint32_t cap = sess->ops->in_stage_cap(sess->dev);
        if (sub->length > cap) {
            sess->stats.rejects_len_cap++;
            r = req_alloc(sess, sub->seq);
            if (!r) {
                return URA_ERR_TABLE_FULL;
            }
            return req_finalize(r, URA_USB_EOPNOTSUPP, NULL, out);
        }
    }

    r = req_alloc(sess, sub->seq);
    if (!r) {
        return URA_ERR_TABLE_FULL;
    }
    r->direction = sub->direction;
    r->endpoint = sub->endpoint;
    r->length = sub->length;
    memcpy(r->setup, sub->setup, 8);
    r->token_driven = token_driven;
    if (token_driven) {
        r->state = URA_REQ_RAW_WAIT_SETUP;
    } else {
        req_deliver_setup(sess, r);
    }
    return URA_OK;
}

int ura_submit(ura_session_t *sess, const ura_wire_submit_t *sub, ura_final_t *out)
{
    return ura_submit_common(sess, sub, out, false);
}
int ura_submit_deferred(ura_session_t *sess, const ura_wire_submit_t *sub, ura_final_t *out)
{
    return ura_submit_common(sess, sub, out, true);
}
int ura_deliver_setup_token(ura_session_t *sess, uint32_t seq, const uint8_t setup[8])
{
    ura_request_t *r;
    if (sess_check(sess) != URA_OK) {
        return URA_ERR_SESSION_GONE;
    }
    if (!setup) {
        return URA_ERR_ARG;
    }
    r = req_find(sess, seq);
    if (!r) {
        return URA_ERR_SEQ_UNKNOWN;
    }
    if (!r->token_driven || r->state != URA_REQ_RAW_WAIT_SETUP) {
        return URA_ERR_STATE;
    }
    if (memcmp(r->setup, setup, 8)) {
        return URA_ERR_ARG;
    }
    if (r->setup_attempts >= URA_MAX_SETUP_ATTEMPTS) {
        return URA_ERR_BACKEND;
    }
    req_deliver_setup(sess, r); /* the one actual token-driven receiver call */
    if (r->state == URA_REQ_RAW_WAIT_SETUP) {
        return URA_TOKEN_SETUP_DEFERRED;
    }
    if (r->state == URA_REQ_TERMINAL || !r->setup_epoch) {
        return URA_ERR_BACKEND;
    }
    return URA_TOKEN_SETUP_ACCEPTED;
}
int ura_request_packet_context(ura_session_t *sess, uint32_t seq, ura_packet_context_t *out)
{
    ura_request_t *r;
    if (!out) {
        return URA_ERR_ARG;
    }
    memset(out, 0, sizeof(*out));
    if (sess_check(sess) != URA_OK) {
        return URA_ERR_SESSION_GONE;
    }
    r = req_find(sess, seq);
    if (!r) {
        return URA_ERR_SEQ_UNKNOWN;
    }
    if (!r->token_driven) {
        return URA_ERR_STATE;
    }
    out->seq = r->seq;
    out->length = r->length;
    out->direction = r->direction;
    out->endpoint = r->endpoint;
    memcpy(out->setup, r->setup, 8);
    out->setup_epoch = r->setup_epoch;
    out->stamp = r->stamp;
    out->stamp_live = r->stamp_live != 0;
    switch (r->state) {
    case URA_REQ_RAW_WAIT_SETUP:
        out->phase = URA_PACKET_WAIT_SETUP;
        break;
    case URA_REQ_IN_STAGED:
        out->phase = URA_PACKET_DATA_STAGED;
        break;
    case URA_REQ_STATUS_PENDING:
        out->phase = URA_PACKET_STATUS_PENDING;
        break;
    case URA_REQ_TERMINAL:
        out->phase = URA_PACKET_TERMINAL;
        break;
    default:
        out->phase = URA_PACKET_WAIT_ARM;
        break;
    }
    return URA_OK;
}

int ura_unlink(ura_session_t *sess, uint32_t target, ura_final_t *out, int *was_pending)
{
    ura_request_t *r;
    if (out) {
        memset(out, 0, sizeof(*out));
    }
    if (was_pending) {
        *was_pending = 0;
    }
    if (sess_check(sess) != URA_OK) {
        return URA_ERR_SESSION_GONE;
    }
    r = req_find(sess, target);
    if (!r || r->state == URA_REQ_TERMINAL) {
        return URA_OK;
    }
    req_abort_context(sess, r);
    if (was_pending) {
        *was_pending = 1;
    }
    return req_finalize(r, URA_USB_ECONNRESET, NULL, out);
}

int ura_notify_bus_reset(ura_session_t *sess, int *finalized)
{
    if (sess_check(sess) != URA_OK) {
        return URA_ERR_SESSION_GONE;
    }
    return sess_drain(sess, URA_USB_ECONNRESET, &sess->stats.finalize_reset, finalized);
}

int ura_notify_disconnect(ura_session_t *sess, int *finalized)
{
    if (sess_check(sess) != URA_OK) {
        return URA_ERR_SESSION_GONE;
    }
    return sess_drain(sess, URA_USB_ECONNRESET, &sess->stats.finalize_disconnect, finalized);
}

/* ------------------------------------------------------------------- pump */

int ura_pump(ura_session_t *sess)
{
    if (sess_check(sess) != URA_OK) {
        return URA_ERR_SESSION_GONE;
    }
    for (unsigned i = 0; i < URA_MAX_REQUESTS; i++) {
        ura_request_t *r = &sess->req[i];
        if (!r->used) {
            continue;
        }
        switch (r->state) {
        case URA_REQ_NEW:
            req_deliver_setup(sess, r);
            break;
        case URA_REQ_SETUP_RETRY:
            if (r->setup_attempts < URA_MAX_SETUP_ATTEMPTS) {
                req_deliver_setup(sess, r);
            }
            break;
        case URA_REQ_SETUP_SENT:
            req_attempt_begin(sess, r);
            break;
        case URA_REQ_IN_STAGED:
            if (r->stamp_live) {
                req_probe_staged(sess, r);
            }
            break;
        case URA_REQ_STATUS_WAIT:
            req_attempt_status(sess, r);
            break;
        case URA_REQ_STATUS_PENDING:
            if (r->stamp_live) {
                req_probe_status(sess, r);
            }
            break;
        default:
            break;
        }
    }
    return URA_OK;
}

/* ------------------------------------------------- completion / re-service */

int ura_request_complete(ura_session_t *sess, uint32_t seq, int32_t status, const uint8_t *data,
                         uint32_t actual, ura_final_t *out)
{
    ura_request_t *r;
    if (out) {
        memset(out, 0, sizeof(*out));
    }
    if (sess_check(sess) != URA_OK) {
        return URA_ERR_SESSION_GONE;
    }
    r = req_find(sess, seq);
    if (!r) {
        return URA_ERR_SEQ_UNKNOWN;
    }
    if (r->state == URA_REQ_TERMINAL) {
        sess->stats.completes_late++;
        return URA_ERR_LATE; /* cancel-vs-complete race: loser suppressed */
    }
    if (r->state == URA_REQ_NEW || r->state == URA_REQ_SETUP_RETRY ||
        r->state == URA_REQ_RAW_WAIT_SETUP) {
        return URA_ERR_STATE; /* nothing guest-accepted: no completion */
    }
    /* No successful DWC commit or STATUS producer exists. Staged bytes,
     * even when genuine, cannot authorize an URB-success final result. */
    if (status >= 0) {
        sess->stats.completes_refused++;
        return URA_ERR_BACKEND;
    }
    if (r->direction == 0 && (data || actual)) {
        return URA_ERR_BACKEND;
    }
    if (status < 0 && (data || actual)) {
        return URA_ERR_BACKEND;
    }
    sess->stats.completes_ok++;
    req_abort_context(sess, r); /* Negative error path only. */
    return req_finalize(r, status, NULL, out);
}

int ura_request_retry_staged(ura_session_t *sess, uint32_t seq, uint8_t *dst, size_t cap,
                             uint32_t *actual)
{
    ura_request_t *r;
    int rc;
    if (actual) {
        *actual = 0;
    }
    if (sess_check(sess) != URA_OK) {
        return URA_ERR_SESSION_GONE;
    }
    if (!dst || !cap) {
        return URA_ERR_ARG;
    }
    r = req_find(sess, seq);
    if (!r) {
        return URA_ERR_SEQ_UNKNOWN;
    }
    if (r->state != URA_REQ_IN_STAGED || !r->stamp_live) {
        return URA_ERR_STATE;
    }
    if (cap < r->staged_len) {
        return URA_ERR_ARG;
    }
    rc = sess->ops->in_retry(sess->dev, &r->stamp, dst, cap);
    if (rc == URA_IN_RETRIED) {
        uint32_t len = sess->ops->in_staged_len(sess->dev);
        sess->stats.retries_ok++;
        if (actual) {
            *actual = (len <= cap) ? len : (uint32_t)cap;
        }
        return URA_OK;
    }
    /* The transaction died (invalidated or registers changed): the same URB
     * cannot complete from the old stamp. Finalize exactly once. */
    req_abort_context(sess, r);
    sess->stats.probes_superseded++;
    req_finalize(r, URA_USB_ECONNRESET, NULL, NULL);
    return URA_ERR_STATE;
}

void ura_get_stats(const ura_session_t *sess, ura_stats_t *out)
{
    if (!sess || !out) {
        return;
    }
    *out = sess->stats;
}
