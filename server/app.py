"""
HapticDC relay server — browse and download CSV files that live on your ESP32 devices.

The files never leave the device unless you click a download. The ESP32 opens
an OUTBOUND HTTPS long-poll to this server (nothing listens on its LAN); when
you open the page or start a download, this server hands the device a small
job ("list" / "get <name> <offset> <length>" are read-only; "ap" restarts the board into AP/settings mode) and streams the answer
straight through to your browser. Nothing is stored here.

Environment
  ADMIN_USER / ADMIN_PASS   browser login (HTTP Basic)  — required
  DEVICES                   "office:TOKEN1,lab:TOKEN2"  — device id : bearer token — required
  CHUNK_BYTES               bytes fetched from the device per job (default 2 MiB)
"""
import asyncio, json, os, re, secrets, time, uuid
from typing import Optional

from fastapi import Depends, FastAPI, HTTPException, Request
from fastapi.responses import FileResponse, JSONResponse, Response, StreamingResponse
from fastapi.security import HTTPBasic, HTTPBasicCredentials

ADMIN_USER = os.environ.get("ADMIN_USER", "")
ADMIN_PASS = os.environ.get("ADMIN_PASS", "")
CHUNK = int(os.environ.get("CHUNK_BYTES", str(2 * 1024 * 1024)))
POLL_HOLD_S = 25          # long-poll hold; keep well under Cloudflare's 100 s
ONLINE_S = 75             # device counts as online if it polled within this
LIVE_HOLD_S = 1.0         # long-poll hold while someone is watching the live view (device then reports ~1x/s)
LIVE_VIEW_S = 8           # live view stays 'on' this long after the last browser request
LIST_TIMEOUT_S = 25
FIRST_BYTE_TIMEOUT_S = 45

TOKENS: dict[str, str] = {}   # token -> device id
for part in filter(None, (p.strip() for p in os.environ.get("DEVICES", "").split(","))):
    dev, _, tok = part.partition(":")
    if dev and tok:
        TOKENS[tok] = dev
if not (ADMIN_USER and ADMIN_PASS and TOKENS):
    raise SystemExit("Set ADMIN_USER, ADMIN_PASS and DEVICES (e.g. office:LONG_RANDOM_TOKEN) — see .env.example")

NAME_RE = re.compile(r"^[A-Za-z0-9._-]{1,40}\.csv$")

app = FastAPI(docs_url=None, redoc_url=None, openapi_url=None)
basic = HTTPBasic()


class Job:
    def __init__(self, op: str, **params):
        self.id = uuid.uuid4().hex[:12]
        self.op = op
        self.params = params
        self.result: "asyncio.Future" = asyncio.get_running_loop().create_future()   # list / error
        self.data: "asyncio.Queue" = asyncio.Queue(maxsize=8)                       # bytes | None(EOF) | str(error)
        self.size: Optional[int] = None

    def wire(self) -> bytes:
        return json.dumps({"id": self.id, "op": self.op, **self.params}, separators=(",", ":")).encode()


class Device:
    def __init__(self, dev_id: str):
        self.id = dev_id
        self.last_seen = 0.0
        self.info: dict = {}
        self.queue: "asyncio.Queue[Job]" = asyncio.Queue()
        self.jobs: dict[str, Job] = {}
        self.lock = asyncio.Lock()      # one job on the wire at a time, fair between list and download chunks
        self.live_until = 0.0           # a browser is watching the live values until this time

    @property
    def online(self) -> bool:
        return time.time() - self.last_seen < ONLINE_S


DEVICES: dict[str, Device] = {d: Device(d) for d in TOKENS.values()}


# ------------------------------------------------------------------ auth
def admin(creds: HTTPBasicCredentials = Depends(basic)) -> str:
    ok = secrets.compare_digest(creds.username.encode(), ADMIN_USER.encode()) & \
         secrets.compare_digest(creds.password.encode(), ADMIN_PASS.encode())
    if not ok:
        time.sleep(1)    # slow brute force a little
        raise HTTPException(401, "Unauthorized", headers={"WWW-Authenticate": "Basic"})
    return creds.username


def device_from_token(request: Request) -> Device:
    h = request.headers.get("authorization", "")
    tok = h[7:] if h.lower().startswith("bearer ") else ""
    found = None
    for t, d in TOKENS.items():                       # constant-time per candidate
        if secrets.compare_digest(t.encode(), tok.encode()):
            found = d
    if not found:
        raise HTTPException(401, "bad token")
    return DEVICES[found]


# ------------------------------------------------------------------ device API
@app.post("/api/device/poll")
async def device_poll(request: Request):
    dev = device_from_token(request)
    try:
        dev.info = json.loads((await request.body()) or b"{}")
    except ValueError:
        dev.info = {}
    dev.last_seen = time.time()
    start = time.time()
    job = None
    while True:
        try:
            job = dev.queue.get_nowait()
            break
        except asyncio.QueueEmpty:
            pass
        held = time.time() - start
        limit = LIVE_HOLD_S if dev.live_until > time.time() else POLL_HOLD_S
        if held >= limit:
            return Response(status_code=204)
        await asyncio.sleep(0.05)
    return Response(job.wire(), media_type="application/json")


@app.post("/api/device/result/{job_id}")
async def device_result(job_id: str, request: Request):
    dev = device_from_token(request)
    job = dev.jobs.get(job_id)
    if not job:
        raise HTTPException(404, "unknown job")
    try:
        body = json.loads(await request.body())
    except ValueError:
        body = {"ok": False, "err": "bad reply"}
    if job.op == "get":
        err = body.get("err", "device error") if isinstance(body, dict) else "device error"
        await job.data.put(str(err))
    elif not job.result.done():
        job.result.set_result(body)
    return {"ok": True}


@app.post("/api/device/data/{job_id}")
async def device_data(job_id: str, request: Request, size: int = 0):
    dev = device_from_token(request)
    job = dev.jobs.get(job_id)
    if not job or job.op != "get":
        raise HTTPException(404, "unknown job")
    job.size = size
    try:
        async for chunk in request.stream():
            if chunk:
                await job.data.put(chunk)
    except Exception:
        await job.data.put("upload interrupted")
        return {"ok": False}
    await job.data.put(None)
    return {"ok": True}


# ------------------------------------------------------------------ job helpers
def get_device(dev_id: str) -> Device:
    d = DEVICES.get(dev_id)
    if not d:
        raise HTTPException(404, "unknown device")
    if not d.online:
        raise HTTPException(503, "device offline")
    return d


async def submit(dev: Device, job: Job) -> Job:
    dev.jobs[job.id] = job
    await dev.queue.put(job)
    return job


async def run_job(dev: Device, op: str, timeout: float = LIST_TIMEOUT_S, **params):
    async with dev.lock:
        job = await submit(dev, Job(op, **params))
        try:
            return await asyncio.wait_for(job.result, timeout)
        except asyncio.TimeoutError:
            raise HTTPException(504, "device did not answer")
        finally:
            dev.jobs.pop(job.id, None)


async def run_list(dev: Device):
    res = await run_job(dev, "list")
    if not isinstance(res, list):
        raise HTTPException(502, "bad reply from device")
    return res


async def fetch_chunk(dev: Device, name: str, store: int, off: int, ln: int):
    """Async generator: yields the bytes of one get-job; raises on device error."""
    async with dev.lock:
        job = await submit(dev, Job("get", name=name, store=store, off=off, len=ln))
        got = 0
        try:
            while True:
                try:
                    item = await asyncio.wait_for(job.data.get(), FIRST_BYTE_TIMEOUT_S)
                except asyncio.TimeoutError:
                    raise RuntimeError("device timeout")
                if item is None:
                    break
                if isinstance(item, str):
                    raise RuntimeError(item)
                got += len(item)
                yield item
        finally:
            dev.jobs.pop(job.id, None)
    if got != ln:
        raise RuntimeError(f"short read ({got} of {ln} bytes)")


# ------------------------------------------------------------------ browser API
@app.get("/api/devices")
async def api_devices(_: str = Depends(admin)):
    out = []
    now = time.time()
    for d in DEVICES.values():
        out.append({"id": d.id, "online": d.online, "age": int(now - d.last_seen) if d.last_seen else None, "info": d.info})
    return JSONResponse(out)


@app.get("/api/devices/{dev_id}/files")
async def api_files(dev_id: str, _: str = Depends(admin)):
    return JSONResponse(await run_list(get_device(dev_id)))


@app.post("/api/devices/{dev_id}/reboot-ap")
async def api_reboot_ap(dev_id: str, _: str = Depends(admin)):
    """Ask the device to restart into AP / settings mode (it shows offline here until it is back on WiFi)."""
    dev = get_device(dev_id)
    res = await run_job(dev, "ap")
    dev.last_seen = 0.0               # it is restarting: show offline immediately
    return JSONResponse(res if isinstance(res, dict) else {"ok": True})


@app.get("/api/devices/{dev_id}/live")
async def api_live(dev_id: str, _: str = Depends(admin)):
    """Latest heartbeat values. Calling this keeps the device in its fast (~1 s) reporting mode for a few seconds."""
    d = DEVICES.get(dev_id)
    if not d:
        raise HTTPException(404, "unknown device")
    d.live_until = time.time() + LIVE_VIEW_S
    return JSONResponse({"online": d.online, "age": round(time.time() - d.last_seen, 1) if d.last_seen else None, "info": d.info})


@app.get("/api/devices/{dev_id}/config")
async def api_get_config(dev_id: str, _: str = Depends(admin)):
    """Current recording-trigger settings and WiFi names (no keys) as stored on the device."""
    return JSONResponse(await run_job(get_device(dev_id), "getcfg"))


def _num(v, lo, hi, name):
    try:
        f = float(v)
    except (TypeError, ValueError):
        raise HTTPException(422, f"{name} must be a number")
    if not (lo <= f <= hi):
        raise HTTPException(422, f"{name} must be between {lo:g} and {hi:g}")
    return f


@app.post("/api/devices/{dev_id}/rec")
async def api_set_rec(dev_id: str, request: Request, _: str = Depends(admin)):
    """Update the recording trigger: mode 0 = fixed interval, 1 = on value change; interval s; dV / dA / dW thresholds."""
    b = await request.json()
    mode = int(_num(b.get("mode"), 0, 1, "Trigger option"))
    iv = _num(b.get("interval"), 0.2, 60, "Interval")
    dv = _num(b.get("dv"), 0, 1000, "Trigger voltage")
    da = _num(b.get("da"), 0, 1000, "Trigger ampere")
    dw = _num(b.get("dw"), 0, 100000, "Trigger watt")
    return JSONResponse(await run_job(get_device(dev_id), "setrec", mode=mode, interval=iv, dv=dv, da=da, dw=dw))


@app.post("/api/devices/{dev_id}/auto")
async def api_set_auto(dev_id: str, request: Request, _: str = Depends(admin)):
    """Auto-record (Bluetooth mode): start when A >= sa, stop after A <= so for st seconds, keep pre seconds before the start."""
    b = await request.json()
    en = 1 if b.get("en") else 0
    sa = _num(b.get("sa"), 0.01, 100, "Start ampere")
    so = _num(b.get("so"), 0, 100, "Stop ampere")
    st = _num(b.get("st"), 1, 3600, "Stop delay")
    pre = _num(b.get("pre"), 0, 10, "Pre-record")
    return JSONResponse(await run_job(get_device(dev_id), "setauto", en=en, sa=sa, so=so, st=st, pre=pre))


@app.post("/api/devices/{dev_id}/ssid2")
async def api_set_ssid2(dev_id: str, request: Request, _: str = Depends(admin)):
    """Enable / rename SSID-2 (backup WiFi). The key is write-only: empty keeps the stored one; forget=true clears it.
    SSID and key travel to the device hex-encoded inside the HTTPS job and are not stored or logged here.
    Applies at the device's next boot."""
    b = await request.json()
    ssid = str(b.get("ssid", ""))
    key = str(b.get("key", ""))
    if len(ssid.encode()) > 32:
        raise HTTPException(422, "SSID is limited to 32 bytes")
    if key and not (8 <= len(key.encode()) <= 64):
        raise HTTPException(422, "WiFi key must be 8-64 characters")
    en = 1 if b.get("en") else 0
    if en and not ssid:
        raise HTTPException(422, "An enabled network needs an SSID")
    return JSONResponse(await run_job(get_device(dev_id), "setssid2", en=en, forget=1 if b.get("forget") else 0,
                                      ssid_h=ssid.encode().hex(), key_h=key.encode().hex()))


@app.get("/d/{dev_id}/{store}/{name}")
async def download(dev_id: str, store: int, name: str, request: Request, _: str = Depends(admin)):
    if not NAME_RE.match(name) or ".." in name or store not in (0, 1):
        raise HTTPException(404, "not found")
    dev = get_device(dev_id)
    entry = next((f for f in await run_list(dev) if f.get("n") == name and f.get("d") == store), None)
    if not entry:
        raise HTTPException(404, "file not found on device")
    if entry.get("r"):
        raise HTTPException(409, "file is being recorded — download it after the recording stops")
    total = int(entry["s"])

    start, end, status = 0, total - 1, 200
    rng = request.headers.get("range", "")
    m = re.match(r"^bytes=(\d*)-(\d*)$", rng)
    if m and (m.group(1) or m.group(2)) and total > 0:
        if m.group(1):
            start = int(m.group(1)); end = int(m.group(2)) if m.group(2) else total - 1
        else:
            start = max(0, total - int(m.group(2))); end = total - 1
        end = min(end, total - 1)
        if start > end or start >= total:
            return Response(status_code=416, headers={"Content-Range": f"bytes */{total}"})
        status = 206
    length = max(0, end - start + 1)

    async def body():
        pos = start
        while pos <= end:
            ln = min(CHUNK, end - pos + 1)
            async for piece in fetch_chunk(dev, name, store, pos, ln):
                yield piece
            pos += ln

    headers = {"Content-Length": str(length), "Accept-Ranges": "bytes",
               "Content-Disposition": f'attachment; filename="{name}"', "Cache-Control": "no-store"}
    if status == 206:
        headers["Content-Range"] = f"bytes {start}-{end}/{total}"
    if length == 0:
        return Response(b"", status_code=status, media_type="text/csv", headers=headers)
    return StreamingResponse(body(), status_code=status, media_type="text/csv", headers=headers)


@app.get("/")
async def index(_: str = Depends(admin)):
    return FileResponse(os.path.join(os.path.dirname(__file__), "static", "index.html"),
                        headers={"Cache-Control": "no-cache"})


@app.get("/healthz")
async def healthz():
    return {"ok": True}
