#pragma once
/*
 * modemctl.h - the modem recovery ladder (1.7). Pure: no hardware, no Arduino. The link is reached
 * only through ModemOps (modem.h has the real one, ModemLinkOps; the host test has a fake), and time
 * comes in as an argument, so all of it runs on a computer.
 *
 * modemEnsureUp() is called once per comms cycle. When the link is up it returns true. When it is
 * not, it runs AT MOST ONE rung per spacing period (15 min), climbing:
 *     MS_RESYNC    AT sync, then ask for registration again
 *     MS_CFUN      radio off and on
 *     MS_PWRKEY    PWRKEY press (skipped when the pin is not wired, pwrkeyPin < 0)
 *     MS_POWERCUT  AT+CPOF if the modem still answers AT (2 s bound), then cut its supply
 *     MS_RESTART   restart the ESP32
 * After MS_RESTART's turn the ladder starts over and the spacing doubles, 15 -> 30 -> 60 min, capped
 * at 60. Success is an HTTP status (modemNoteHttp), not registration: only that resets both and puts
 * the ladder back at the bottom, so a reattach between rungs keeps its place. A fresh failure after
 * a success steps at once.
 *
 * Registration denied (+CEREG: <n>,3 on 2 checks in a row) is a SIM or plan fault that no reset
 * can fix, so the rungs MS_CFUN..MS_RESTART are skipped: only MS_RESYNC runs, once an hour (an
 * hour after the last rung of any kind), and `next` is left where it was. Once per episode, at the
 * first check after a retry has failed, one clean cut (MS_POWERCUT's action, counted there) makes the
 * modem read the USIM again; the hourly retries keep their times. `denied` counts episodes,
 * not checks: an episode ends only with registration (LINK_UP). A searching or dead check inside it
 * (a reset modem comes back searching before it is refused again) does not end it, so those get
 * the hourly retry too, never a second cut; the supervisor's 6 h cut is the backstop for a modem
 * that dies mid-episode. The episode, and its one cut, survive an ESP restart.
 *
 * Registered with no PDP context (CEREG 1/5, PDP activation fails) is the lapsed-pack signature.
 * The ladder walks normally; `nopdp` counts episodes (ended by any other state). A link that reads
 * LINK_UP while MODEM_XPORT_FAILS posts in a row got no HTTP status (modemNoteHttp: no answer,
 * TLS 715, DNS) is the same fault: a NOPDP episode whose rungs run on the usual spacing, but
 * modemEnsureUp() still returns true so the next post can prove recovery. Only an HTTP status ends
 * the streak and that episode: a reattach after a rung, or an ESP restart, keeps both, so a link
 * that never answers climbs the whole ladder at its designed spacing instead of looping the bottom.
 *
 * DNS: modemNoteHttp() is told every HTTP result. After 2 DNS errors (HTTP 713/714 from the modem,
 * or a DNS +CME ERROR, MODEM_EDNS) on one attach, ModemOps::dnsFallback() runs once for that
 * attach and `dnsfb` counts it. Whatever the modem answers is ignored: it is not retried until the
 * next attach, and it never moves the ladder. An attach is the first LINK_UP after anything else.
 *
 * Every counter is a saturating uint16_t. Times are wrap-safe: (uint32_t)(now - then) < period.
 *
 * Restart: the ESP32's own rung would forget the ladder, so Task 13 keeps the ModemCtl in
 * RTC_NOINIT memory and calls modemCtlResume() at boot. A valid controller keeps its counters,
 * `next` and the doubled spacing; its last-step time belonged to the old millis() and is dropped,
 * so the first failure of the new boot steps at once. Anything else (cold power-up) is reset.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "config.h"

enum ModemStep : uint8_t { MS_RESYNC, MS_CFUN, MS_PWRKEY, MS_POWERCUT, MS_RESTART, MS_COUNT };

/* What ModemOps::check() found. */
enum LinkState : uint8_t {
  LINK_UP,         // registered (CEREG 1/5) and the PDP context is active
  LINK_SEARCHING,  // CEREG 0/2/4, or an answer that could not be read
  LINK_DENIED,     // CEREG 3
  LINK_NOPDP,      // CEREG 1/5 but the PDP context will not come up
  LINK_DEAD,       // no answer to AT
};

// postBatch() results other than an HTTP status
#define MODEM_EFAIL (-1)                     // the exchange did not complete
#define MODEM_ETOOBIG (-3)                   // over AT+HTTPDATA's 60000-byte ceiling
#define MODEM_EDNS (-5)                      // a +CME ERROR that names DNS
#define MODEM_EKEY (-6)                      // the key is not 64 hex digits; nothing was sent
#define MODEM_ELONG (-7)                     // a command would not fit its buffer; nothing more was sent
#define MODEM_EBIG (-8)                      // an HTTP reply larger than the caller's buffer
#define MODEM_ENOCLOCK (-9)                  // getSigned17: no clock this power-up; nothing was sent
#define MODEM_EARG (-10)                     // a path, query or body the driver cannot send; nothing was sent
#define MODEM_STEPS_JSON_MAX 128             // longest modemStepsJson() output (120) with its NUL, rounded up
#define MODEM_STEP_MS 900000u                // 15 min between rungs
#define MODEM_SPACING_MAX_MS 3600000u        // the doubled spacing stops at 60 min
#define MODEM_DENIED_RETRY_MS 3600000u       // registration retry while denied
#define MODEM_XPORT_FAILS 3                  // posts in a row with no HTTP status that make a NOPDP episode
#define MODEMCTL_MAGIC 0x4D43544Cu           // "MCTL": a ModemCtl that survived a restart

struct ModemOps {
  virtual LinkState check() = 0;
  virtual void resync() = 0;
  virtual void cfunCycle() = 0;
  virtual void pwrkey() = 0;
  virtual bool answersAt() = 0;              // short bound
  virtual void cpof() = 0;                   // 2 s bound
  virtual void powerCut(uint32_t offMs) = 0;
  virtual void restart() = 0;
  virtual void dnsFallback() = 0;            // its answer is ignored
  virtual ~ModemOps() {}
};

struct ModemCtl {
  uint16_t steps[MS_COUNT];  // rungs run, by rung
  uint8_t next;              // the rung the next failure runs
  uint32_t lastStepMs;       // when the last rung ran (valid while `stepped`)
  // 1.7 additions
  uint16_t denied, nopdp, dnsfb;
  uint32_t spacingMs;        // 15 min, doubled after each MS_RESTART, at most 60
  bool stepped;              // a rung has run since the last success / boot
  uint8_t deniedStreak;      // consecutive LINK_DENIED checks
  bool inDenied, inNopdp;    // inside an episode
  bool attached;             // the last check was LINK_UP
  uint8_t dnsErrs;           // DNS errors on this attach
  bool dnsDone;              // the fallback ran on this attach
  uint8_t deniedRetries;     // registration retries in this denied episode
  bool deniedCut;            // the episode's one clean cut has run
  uint8_t xportFails;        // consecutive posts with no HTTP status, across attaches and restarts
  int8_t pwrkeyPin;
  uint32_t magic;
  ModemOps *ops;
};

static inline void modemSat(uint16_t &v) { if (v < 0xFFFF) v++; }

inline void modemCtlInit(ModemCtl &c, ModemOps *ops, int pwrkeyPin = PIN_MODEM_PWRKEY) {
  memset(&c, 0, sizeof c);
  c.next = MS_RESYNC;
  c.spacingMs = MODEM_STEP_MS;
  c.pwrkeyPin = (int8_t)(pwrkeyPin < 0 ? -1 : pwrkeyPin);
  c.magic = MODEMCTL_MAGIC;
  c.ops = ops;
}

/* Boot: keep a controller that survived an ESP restart (RTC_NOINIT), reset anything else. */
inline void modemCtlResume(ModemCtl &c, ModemOps *ops, int pwrkeyPin = PIN_MODEM_PWRKEY) {
  bool ok = c.magic == MODEMCTL_MAGIC && c.next < MS_COUNT && c.spacingMs >= MODEM_STEP_MS &&
            c.spacingMs <= MODEM_SPACING_MAX_MS;
  if (!ok) { modemCtlInit(c, ops, pwrkeyPin); return; }
  c.ops = ops;
  c.pwrkeyPin = (int8_t)(pwrkeyPin < 0 ? -1 : pwrkeyPin);
  c.stepped = false;          // lastStepMs was the old boot's millis()
  c.attached = false;
  c.deniedStreak = 0;
  // Kept: the transport streak and the episodes (inDenied with its one cut, inNopdp). The restart
  // was a rung; it proved nothing, so it must not start the ladder or the counts again.
}

/* The clean cut: CPOF first if the modem still answers AT, then the supply. The supervisor's 6 h
   cut (Task 12) calls this too. */
inline void modemCleanCut(ModemOps &ops, uint32_t offMs = 5000) {
  if (ops.answersAt()) ops.cpof();
  ops.powerCut(offMs);
}

static inline void modemRun(ModemCtl &c, ModemStep s, uint32_t nowMs) {
  modemSat(c.steps[s]);
  c.lastStepMs = nowMs;
  c.stepped = true;
  ModemOps &o = *c.ops;
  switch (s) {
    case MS_RESYNC: c.next = MS_CFUN; o.resync(); break;
    case MS_CFUN: c.next = MS_PWRKEY; o.cfunCycle(); break;
    case MS_PWRKEY: c.next = MS_POWERCUT; o.pwrkey(); break;
    case MS_POWERCUT: c.next = MS_RESTART; modemCleanCut(o); break;
    default:
      // Everything is written down before the restart, which on the box does not return.
      c.next = MS_RESYNC;
      c.spacingMs = c.spacingMs >= MODEM_SPACING_MAX_MS / 2 ? MODEM_SPACING_MAX_MS : c.spacingMs * 2;
      o.restart();
      break;
  }
}

/* The next rung, if the spacing since the last one has passed. */
static inline void modemStep(ModemCtl &c, uint32_t nowMs) {
  if (c.stepped && (uint32_t)(nowMs - c.lastStepMs) < c.spacingMs) return;
  ModemStep s = c.next < MS_COUNT ? (ModemStep)c.next : MS_RESYNC;
  if (s == MS_PWRKEY && c.pwrkeyPin < 0) s = MS_POWERCUT;
  modemRun(c, s, nowMs);
}

/* True when data is up. Otherwise at most one rung, as described at the top. */
inline bool modemEnsureUp(ModemCtl &c, uint32_t nowMs) {
  if (!c.ops) return false;
  LinkState st = c.ops->check();
  if (st == LINK_UP) {
    // Registration ends a denied episode. It does not reset the ladder or the transport streak:
    // only an HTTP status (modemNoteHttp) proves the path.
    if (!c.attached) { c.attached = true; c.dnsErrs = 0; c.dnsDone = false; }
    c.deniedStreak = 0;
    c.inDenied = false;
    if (c.xportFails < MODEM_XPORT_FAILS) {
      c.inNopdp = false;
      return true;
    }
    // Registered with a PDP context, yet the posts get no HTTP answer: a stuck context in all but
    // name. A NOPDP episode, one rung per spacing; true so the next post can prove recovery.
    if (!c.inNopdp) { c.inNopdp = true; modemSat(c.nopdp); }
    modemStep(c, nowMs);
    return true;
  }
  c.attached = false;

  if (st == LINK_DENIED) {
    if (c.deniedStreak < 0xFF) c.deniedStreak++;
  } else {
    c.deniedStreak = 0;                      // an open episode stays open until LINK_UP
  }
  if (st == LINK_NOPDP) {
    if (!c.inNopdp) { c.inNopdp = true; modemSat(c.nopdp); }
  } else if (c.xportFails < MODEM_XPORT_FAILS) {
    c.inNopdp = false;                       // a transport-streak episode lasts through a reattach
  }

  if (c.inDenied || c.deniedStreak >= 2) {
    if (!c.inDenied) { c.inDenied = true; modemSat(c.denied); c.deniedRetries = 0; c.deniedCut = false; }
    // Once per episode, as soon as a retry has failed: a clean cut, so the modem reads the USIM
    // afresh (a stale USIM state can keep a rejection alive). The hourly cadence is not moved.
    if (c.deniedRetries >= 1 && !c.deniedCut) {
      c.deniedCut = true;
      modemSat(c.steps[MS_POWERCUT]);
      modemCleanCut(*c.ops);
      return false;
    }
    if (c.stepped && (uint32_t)(nowMs - c.lastStepMs) < MODEM_DENIED_RETRY_MS) return false;
    modemSat(c.steps[MS_RESYNC]);            // registration retry only; `next` is kept
    c.lastStepMs = nowMs;
    c.stepped = true;
    if (c.deniedRetries < 0xFF) c.deniedRetries++;
    c.ops->resync();
    return false;
  }

  modemStep(c, nowMs);
  return false;
}

/* 713 / 714: the modem's DNS failures in +HTTPACTION. MODEM_EDNS: a DNS +CME ERROR. */
inline bool modemIsDnsError(int status) { return status == 713 || status == 714 || status == MODEM_EDNS; }

/* Tell the ladder each HTTP result (postBatch's return). An HTTP status 100-599 (or MODEM_EBIG, a
   status whose reply was too big to keep) proves the path: it ends the transport streak and its
   episode and puts the ladder back at the bottom with the base spacing. Nothing-sent refusals are
   ignored; every other result (no answer, TLS 715, DNS) extends the streak. Runs the DNS fallback
   when it is due. */
inline void modemNoteHttp(ModemCtl &c, int status) {
  if ((status >= 100 && status <= 599) || status == MODEM_EBIG) {
    c.xportFails = 0;
    c.next = MS_RESYNC;
    c.spacingMs = MODEM_STEP_MS;
    c.stepped = false;
    c.inNopdp = false;
  } else if (status != MODEM_EKEY && status != MODEM_ETOOBIG && status != MODEM_ELONG && status != MODEM_ENOCLOCK &&
             status != MODEM_EARG && c.xportFails < 0xFF)
    c.xportFails++;
  if (!modemIsDnsError(status)) return;
  if (c.dnsErrs < 0xFF) c.dnsErrs++;
  if (c.dnsErrs < 2 || c.dnsDone || !c.ops) return;
  c.dnsDone = true;
  modemSat(c.dnsfb);
  c.ops->dnsFallback();
}

/* What the box does with a photo after postPhoto17. 201 stored / 200 already_here: done, delete it.
   400 / 413 / 507, or a photo the driver refuses as it stands (too big, bad query): final, a resend
   would fail the same way. Everything else (401, 403, 5xx, 7xx, no answer, no key): try again later. */
enum PhotoOutcome { PHOTO_DONE, PHOTO_FINAL, PHOTO_RETRY };
inline PhotoOutcome modemPhotoOutcome(int status) {
  if (status == 200 || status == 201) return PHOTO_DONE;
  if (status == 400 || status == 413 || status == 507 || status == MODEM_ETOOBIG || status == MODEM_ELONG ||
      status == MODEM_EARG)
    return PHOTO_FINAL;
  return PHOTO_RETRY;
}

/* {"resync":N,"cfun":N,"pwrkey":N,"powercut":N,"restart":N,"denied":N,"nopdp":N,"dnsfb":N}.
   Returns its length, or 0 with out = "" (when cap > 0) if it does not fit. */
inline size_t modemStepsJson(const ModemCtl &c, char *out, size_t cap) {
  if (!out || cap == 0) return 0;
  int n = snprintf(out, cap,
                   "{\"resync\":%u,\"cfun\":%u,\"pwrkey\":%u,\"powercut\":%u,\"restart\":%u,"
                   "\"denied\":%u,\"nopdp\":%u,\"dnsfb\":%u}",
                   (unsigned)c.steps[MS_RESYNC], (unsigned)c.steps[MS_CFUN], (unsigned)c.steps[MS_PWRKEY],
                   (unsigned)c.steps[MS_POWERCUT], (unsigned)c.steps[MS_RESTART], (unsigned)c.denied,
                   (unsigned)c.nopdp, (unsigned)c.dnsfb);
  if (n < 0 || (size_t)n >= cap) { out[0] = 0; return 0; }
  return (size_t)n;
}
