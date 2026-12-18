import asyncio, json, os, time, urllib.request, sys
from regoggles_ble import BleClient
ADDR=os.environ.get("RG_BLE_ADDR", "01:02:03:04:05:5D"); DEV="http://192.168.9.1:8080"
def rest(m,p,b=None,t=None):
    r=urllib.request.Request(DEV+p,method=m); r.add_header("Content-Type","application/json")
    if t: r.add_header("Authorization","Bearer "+t)
    d=json.dumps(b).encode() if b is not None else None
    with urllib.request.urlopen(r,d,timeout=10) as x: return json.loads(x.read())
tok=rest("POST","/v1/auth/login",{"user":"root","password":os.environ["RG_PW"]})["token"]
def stats():
    return rest("POST","/v1/call",{"object":"regoggles.input","method":"input.stats"},tok).get("result",{})
async def main():
    s0=stats()
    c=BleClient(ADDR); await c.connect()
    print("STORM+WATCH UP — PRESS NOW", flush=True)
    end=time.monotonic()+60
    n=ok=0; lat=[]
    while time.monotonic()<end:
        try:
            t0=time.monotonic()
            r=await c.request_async("POST /v1/call", {"object": "regoggles.system", "method": "sys.info", "args": {}},timeout=15)
            n+=1
            if r.get("code")==0: ok+=1; lat.append(time.monotonic()-t0)
        except Exception: n+=1
    await c.disconnect()
    s1=stats()
    lat.sort()
    print(f"H2-storm: n={n} ok={ok} p50={lat[len(lat)//2]*1000:.0f}ms max={lat[-1]*1000:.0f}ms", flush=True)
    print(f"H2-keys: events {s0.get('events_total')} -> {s1.get('events_total')} "
          f"(+{s1.get('events_total',0)-s0.get('events_total',0)})", flush=True)
asyncio.run(main())
