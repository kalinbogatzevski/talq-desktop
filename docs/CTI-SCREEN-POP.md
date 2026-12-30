# Caller screen-pop and colleague cards — integrating your own systems

TalQ can show a card about a **person**: the customer whose call is ringing, or
the colleague whose picture someone just clicked. It works with whatever
telephony, customer system and HR system you already run, because TalQ
implements only the *client* half and knows nothing about any of them.

Every endpoint here is **optional and independent**. The two colleague-facing
ones (§5, §6) have nothing to do with telephony — a site with no phone system at
all can implement those on their own.

This document is the contract. Implement it and TalQ will work against your
setup with no changes to TalQ and no custom build.

If you would rather start from something that runs,
[CTI-INTEGRATION-EXAMPLES.md](CTI-INTEGRATION-EXAMPLES.md) is a walkthrough with
a complete working integration in about a hundred lines, plus notes on wiring it
to Asterisk, FreeSWITCH or a webhook-based cloud PBX.

## What you provide

Two things for the **caller pop**, and they can be the same service or two:

1. **An event source** — a WebSocket server that tells a desktop when its
   extension is ringing.
2. **A card source** — an HTTP endpoint that turns a phone number into
   something worth showing.

Then two optional extras for **colleagues**, both plain HTTP on the same base
URL and credential, neither involving a phone system:

3. **A colleague card source** (§6) — turns a Nextcloud username into the same
   kind of card, shown when someone clicks that person's picture.
4. **Shift status** (§5) — says whether a colleague is working right now.

TalQ never talks to your PBX. It never places, answers, transfers or ends a
call. It watches, and it draws what you send it.

## Configuration

Under **Settings → ERP pairing** the user supplies:

| Field | Meaning |
| --- | --- |
| Call service address | `wss://your-host:port` — your event source |
| Customer system address | `https://your-erp.example` — base for pairing, the caller card, the colleague card and shift status |

A distribution may ship defaults for both so nobody types a URL.

### Transport requirements

`wss://` and `https://` are **required** for anything but `localhost`. TalQ
refuses plaintext elsewhere and says so in Settings. This is not
configurable, and the reason is below under Security.

**Corporate proxies.** TalQ opens this WebSocket through whatever proxy
Windows is configured with. If your desks sit behind one, prefer the standard
secure web port: a restrictive proxy commonly permits a tunnelled connection
only to port 443 and refuses everything else, so an event source on an unusual
port can be unreachable from exactly the machines you most want it on. If the
proxy also demands a username and password, TalQ cannot authenticate to it and
will report that rather than reconnecting silently.

## 1. Pairing — how a desktop gets a credential

TalQ never asks the user for their password to your system. Instead it uses a
browser approval flow, so approval happens in a session the user already
trusts.

```
POST {customer_system}/api/v1/cti/pair/start
     {"device": "<hostname>"}
  -> 200 {"pair_token": "...", "approve_url": "https://...", "poll_interval": 3}
```

TalQ opens `approve_url` in the user's browser. Your page authenticates them
however you normally do, shows what is being authorised, and records approval.

```
POST {customer_system}/api/v1/cti/pair/poll
     {"pair_token": "..."}
  -> 202  still waiting for the human
  -> 200  {"api_key": "...", "extension": "100", "display_name": "..."}
  -> 410  denied, expired, or already claimed
```

TalQ stores `api_key` and uses it for everything afterwards. Return it exactly
once.

**`extension` matters.** It is how you tell TalQ which extension this user
owns. If you return it empty or null, TalQ will tell the user they are paired
but no extension is linked to their account — because otherwise they would get
a device that pairs successfully and then silently never pops anything.

**Implementer notes, learned the hard way:**

- Put CSRF protection on the approval POST. Without it, an attacker can start a
  pairing themselves, lure a signed-in user into approving it cross-site, then
  poll and collect that user's credential.
- Scope any unauthenticated allowance for `pair/start` and `pair/poll` to the
  request **path**, not the raw URI. A URI includes the query string, so an
  unanchored match lets `?x=/api/v1/cti/pair/start` open the gate for a request
  routed somewhere else entirely.
- `approve_url` must be `http`/`https`. TalQ refuses to open anything else.

## 2. The event source — WebSocket

TalQ connects to your `wss://` endpoint and sends one frame:

```json
{"token": "<the api_key from pairing>"}
```

Validate it. Then either accept:

```json
{"type": "ready", "extension": "100", "display_name": "Demo Agent"}
```

or reject:

```json
{"type": "error", "error": "unauthorised"}
```

⚠ **Only send `error` when the credential is genuinely bad.** TalQ treats
`unauthorised` and `no-extension` as terminal and stops retrying for the
session — which is correct for a revoked key and disastrous for a five-minute
outage of your own backend. If *you* are broken, close the socket without a
frame; TalQ treats that as retryable and reconnects with backoff. Any error
code TalQ does not recognise is also treated as retryable.

### Events

```json
{"type":"ring","call_id":"<opaque>","extension":"100",
 "caller":"+27210000000","direction":"inbound","ts":1787602524}

{"type":"end","call_id":"<opaque>",
 "reason":"answered_by_me|answered_elsewhere|missed|busy|cancelled"}
```

- `call_id` is opaque to TalQ but **must be stable across the whole call** and
  shared by every extension ringing for it. That is what lets a hunt-group call
  dismiss the other agents' cards when one person answers.
- `caller` may be empty for a withheld number. TalQ still shows a card.
- Send `ring` **once per extension per call**. If your telephony emits several
  events for one ringing phone, collapse them; TalQ will ignore an exact
  duplicate `call_id`, but it cannot merge two different ids for one call.
- `answered_elsewhere` is what dismisses a losing agent's card. If you cannot
  distinguish it from `cancelled`, prefer `cancelled` — a card that lingers is
  better than one that claims the wrong thing.

TalQ answers WebSocket pings and sends its own roughly every 25 seconds; if
nothing arrives for about 70 seconds it assumes the connection is dead and
reconnects. Keep the socket alive or expect reconnects.

## 3. The caller card source — HTTP

When a `ring` arrives, TalQ asks your system who is calling, using **the
agent's own credential**:

```
GET {customer_system}/api/v1/pbx/screen-pop/{phone}
X-API-Key: <the api_key from pairing>
```

Because the request carries that user's credential, you can and should return
different content to different people. A field someone may not see should be
**absent**, not blanked — TalQ shows nothing and cannot tell the difference.

> Use `X-API-Key`. `Authorization: Bearer` is not used, because it is commonly
> stripped by web servers before the application ever sees it.

### The response

TalQ renders whatever you send. It does not know what a "balance" or a
"contract" is, and it does no formatting whatsoever.

```json
{
  "known": true,
  "title": "Jane Example",
  "subtitle": "Account 88123  ·  +27 21 000 0000",
  "badges": [ {"text": "OUTAGE", "style": "danger"} ],
  "fields": [
    {"label": "Balance due", "value": "R 1 234.56", "style": "warning"},
    {"label": "Contract 1001", "value": "expires 2027-03-01"}
  ],
  "actions": [
    {"label": "Open customer", "url": "/customers/88123"}
  ],
  "max_fields": 8
}
```

An unrecognised caller is simply:

```json
{"known": false}
```

| Key | Notes |
| --- | --- |
| `known` | required; everything else is optional |
| `title` | the headline. Falls back to the phone number |
| `subtitle` | one line under it |
| `badges[]` | short chips. `text` + optional `style` |
| `fields[]` | **ordered**, most important first — the tail is what gets cut |
| `actions[]` | rendered as buttons, in order |
| `max_fields` | how many rows to show. Omit for the default (6) |

**Everything is a display-ready string.** Currency symbols, separators, date
formats, translation and time zones are yours. TalQ prints what it is given.

### `style`

A closed set: `normal`, `muted`, `warning`, `danger`. Anything else — including
a colour value — is drawn as `normal`.

This is deliberate. TalQ guarantees readable contrast in all its themes, and it
cannot do that for arbitrary colours. Note that unknown values *degrade* rather
than fail, so a newer server cannot blank an older client's card.

### `max_fields`

You choose how many rows your card is worth, so showing one more contract never
requires a new TalQ release. TalQ enforces an upper bound of **14** — a card
taller than the screen cannot be read or dismissed. Rows beyond the limit are
not silently dropped; the card says how many were left out.

### `actions[].url`

Absolute, or relative to the customer system address. **Only `http` and
`https` are opened** — the card is an unprompted pop-up, so anything that could
launch a local handler is refused.

## 4. Click-to-dial — optional

If your bridge can place calls, say so in `ready`:

```json
{"type": "ready", "extension": "100", "display_name": "Demo Agent", "can_dial": true}
```

Omit it, or send `false`, and TalQ leaves the dial control out entirely. A
button that cannot work is worse than no button, so this is opt-in rather than
assumed — an older bridge that says nothing gets no dial UI, which is correct.

TalQ then asks:

```json
{"type": "dial", "number": "+27210000000"}
```

and you answer:

```json
{"type": "dial-result", "ok": true,  "detail": "ringing"}
{"type": "dial-result", "ok": false, "detail": "bad-number"}
```

`detail` is a short machine-readable reason so the client can say something
specific: `ringing`, `bad-number`, `too-soon`, `not-enabled`, `pbx-unreachable`.

**Note what the request does not contain: an extension.** Take it from the
credential on the connection, never from the message. A client that could name
its own extension could place calls billed to a colleague and showing their
caller ID.

**Implementer notes, and these are the ones that bite:**

- **Ring the agent's own phone first, then connect to the destination.**
  Dialling straight out and bridging afterwards bypasses whatever outbound
  routing, permissions and call recording your phone system already applies.
- **Validate the destination as an allowlist, not by escaping.** If your
  control protocol is line-delimited — AMI is, and so are several others — a
  number containing a carriage return does not corrupt one field, it ends your
  command and lets the rest be read as further commands. Refuse anything that
  is not digits.
- **Give dialling its own credential.** Everything else in this protocol is
  read-only, and that is worth keeping true: if the same credential both
  watches events and places calls, a defect anywhere in the screen-pop path
  becomes a defect that can dial. Two credentials cost nothing.
- **Do not grant the permission that allows running commands.** Many telephony
  APIs let an originate request name an application to execute. If yours does,
  the account must not be able to reach it, and your code should use the
  extension/context form regardless.
- **Rate-limit per agent.** A double-click, or a client retrying a failed
  request, must not become a burst of real phone calls.

## 5. Colleague shift status — optional

Nothing to do with the phone system, but it reuses the credential and base URL
you already configured above, so it is documented here rather than in a second
place.

TalQ can show whether the colleague you are talking to is **actually working**
right now, as opposed to merely having the app open. Presence and shift status
answer different questions, and the interesting case is when they disagree: a
green dot at 22:00 does not mean anyone is going to answer.

If you do not implement this endpoint, TalQ simply never shows the indicator.

```
POST {erp_base}/api/v1/hr/shift-status
X-API-Key: <the agent's own credential>
Content-Type: application/json

{"nc_usernames": ["sam", "alex", "kim"]}
```

You answer:

```json
{"statuses": {
    "sam":  {"state": "on_shift",  "label": "On shift"},
    "alex": {"state": "on_break",  "label": "On break",
             "since": 1765360800, "until": 1765362600},
    "lee":  {"state": "out_of_office", "label": "OOO"},
    "kim":  {"state": "unknown",   "label": ""}
}}
```

`state` is a closed set: `on_shift`, `on_break`, `off_shift`,
`out_of_office`, `unknown`. TalQ picks the colour and the layout from `state`
and never parses `label`, so you can reword the display text — "Rostered",
"Off duty", a translation — without anyone shipping a new desktop build. A state
this build has never heard of degrades to `unknown` rather than blanking, so you
can add one safely.

Two parts of the answer are optional, and an answer without them behaves exactly
as it did before they existed:

- **`out_of_office`** (label `OOO`) is drawn with a light-blue marker. When a
  colleague is both out of the office and, say, on a break, *you* decide which
  one to send: TalQ shows the one state it receives, so rank them on your side
  (out of office beats every other state).
- **`since` and `until`**, on `on_break` only, are UTC unix seconds as plain
  integers: when the break started and when it is due to end. While `until` is
  still ahead, TalQ adds it to the words — "On break until 12:30", in the
  viewer's local time and the system's own 12/24-hour style — and when `until`
  has passed it drops the time again by itself. A label with details after
  " - " or " · " keeps them as their own part after the time. A clock-in or
  clock-out written as "- in 07:02" or "- out 16:05" (any state) is shown as
  "· clocked in 07:02" or "· clocked out 16:05", so a break reads
  "On break until 12:30 · clocked in 07:02". `since` is read but not shown.
  A value that is missing, not an integer, zero or negative is ignored, so is a
  pair where `until` is not after `since`, and both keys are ignored on any
  other state.

Rules worth knowing before you implement it:

- **Return every name you were asked about.** A name you cannot resolve comes
  back as `unknown`, not omitted. TalQ then stops asking about it for a while;
  omit it and it will ask again on every poll forever.
- **`unknown` must be indistinguishable from "no permission".** It is what TalQ
  draws nothing for, and that is the point: a refused request, a timeout and an
  unmapped colleague should all look the same to the person reading the screen.
  Do not return 403 for a caller who simply may not see this — return `unknown`.
- **Decide the policy yourself.** Who may see whose schedule is your call and
  must be enforced on your side. TalQ has no permission model and cannot filter
  for you.
- **Say as little as possible.** The states are deliberately coarse. There
  is no field for the working window or the team, because "not available now"
  is what a colleague needs and a full schedule is not. The only times are a
  break's optional `since` and `until`; send `until` only when you are happy
  for every colleague who can see this status to read when the break ends.
- **At most 100 names per request.** TalQ clamps its own batches; reject
  anything larger with a 400.
- TalQ polls at about two minutes, and asks immediately when a conversation is
  opened. Expect a handful of requests per client per hour, not per minute.

## 6. Colleague card — optional

Clicking a colleague's avatar in TalQ opens a card about that person. Its
contents are **entirely yours to define**: TalQ renders whatever this endpoint
sends, in the order it sends it, and knows nothing about what a "job title" or
an "extension" is.

This is the same card format as §3, keyed by Nextcloud username instead of
phone number. If you already implement the screen-pop card, you already have
almost all of this.

```
GET {customer_system}/api/v1/people/card/{nc_username}
X-API-Key: <the api_key from pairing>
```

You answer with exactly the §3 response:

```json
{
  "known": true,
  "title": "Sam Example",
  "subtitle": "Support Engineer  ·  Network Operations",
  "badges": [ {"text": "Paired", "style": "normal"} ],
  "fields": [
    {"label": "Extension", "value": "200"},
    {"label": "Email",     "value": "sam@example.com"}
  ],
  "actions": [ {"label": "Open in HR", "url": "/hr/employees/1042"} ],
  "max_fields": 8
}
```

Someone you do not recognise, or do not wish this viewer to see, is:

```json
{"known": false}
```

Everything from §3 applies unchanged — `style`, `max_fields`, `actions[].url`,
and "everything is a display-ready string". What is worth stating separately:

- **`{"known": false}` must be indistinguishable from "may not see".** Do not
  return 403 for a viewer who simply lacks permission; return `known: false`.
  TalQ has no permission model, cannot filter for you, and draws the same
  nothing for a refusal, a timeout and a person you have never heard of.
- **A field someone may not see is absent, not blanked.** The request carries
  that user's own credential precisely so you can vary the answer per viewer.
- **Fetched once, when the card opens.** There is no polling. A job title does
  not change while someone looks at it, so one request per click is the whole
  cost.
- **TalQ never asks about an id containing `/`.** A Nextcloud actor id can be a
  bot's (`bots/…`), and putting one in a request path would be a path walk made
  with the viewer's own credential, so those are filtered client-side and the
  card simply shows no rows for them. Guest ids are opaque session hashes with
  no `/`, so those **do** reach you — answer `{"known": false}`.
- **Omitting this endpoint is a supported configuration.** The card still opens
  and still shows the colleague's name, picture and Nextcloud presence — and
  their shift status if you implement §5. The two endpoints are independent;
  implement either, both, or neither.
- **Consider what you are widening.** A desk extension or a job title that no
  ordinary staff member can see in your own web UI does not become less
  sensitive here. Decide the exposure deliberately, and enforce it on your side.

## Security

Worth stating plainly, because the failure modes are not obvious:

- **One credential now reads more than customer records.** The key issued at
  pairing is what TalQ presents for the caller card, the colleague card *and*
  shift status. Anyone who can read it can read all three as that user, which is
  why plaintext is refused off `localhost`. Scope it to exactly those reads.
- **The colleague card widens who sees what — decide that deliberately.** A desk
  extension or a job title that no ordinary member of staff can see in your own
  web UI does not become less sensitive because a chat client renders it. The
  request carries the viewer's own credential precisely so you can answer
  differently per viewer; use that rather than shipping one card to everyone.
- **Scope the credential narrowly.** It should do nothing but read screen-pop
  cards. Give it an expiry and make it revocable per device.
- **Prefer a read-only event source.** If your daemon holds telephony
  credentials, they should not be able to originate or redirect calls. A bug in
  a screen-pop must never be able to disturb the phones.
- **Return only what that user may see.** TalQ has no permission model and
  cannot filter for you.

## Behaviour you can rely on

- The card never takes keyboard focus. A call arriving mid-sentence will not
  eat what the user is typing.
- It is dismissed by call state, never a timer, so it cannot vanish while the
  caller is still holding.
- If the agent answers, the card stays — that is when its contents matter most.
- If your card source is slow, fails, or does not recognise the number, the
  card still appears with the phone number on it. Something is better than
  nothing at the moment the user knows least.
- If the socket drops, cards are cleared rather than left showing stale calls.
