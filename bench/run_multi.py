#!/usr/bin/env python3
import concurrent.futures, json, os, signal, subprocess, time

BIN = "./src/kirginc-reader/kirginc-reader"
CANDS = [
    "https://tr.wikipedia.org/wiki/Ankara", "https://example.org/",
    "https://www.gnu.org/", "https://www.kernel.org/", "https://www.ietf.org/",
    "https://www.w3.org/", "https://www.python.org/", "https://www.lua.org/",
    "https://www.sqlite.org/", "https://musl.libc.org/", "https://busybox.net/",
    "https://suckless.org/", "https://curl.se/", "https://git-scm.com/",
    "https://www.debian.org/", "https://archlinux.org/", "https://alpinelinux.org/",
    "https://www.freebsd.org/", "https://www.openbsd.org/", "https://www.netbsd.org/",
    "https://www.postgresql.org/", "https://ziglang.org/", "https://llvm.org/",
    "https://gcc.gnu.org/", "https://man7.org/", "https://news.ycombinator.com/",
    "https://lobste.rs/", "https://lite.cnn.com/", "https://text.npr.org/",
    "https://www.nginx.org/", "https://www.openssl.org/", "https://www.rust-lang.org/",
    "https://go.dev/", "https://www.rfc-editor.org/", "https://httpbin.org/html",
    "https://www.php.net/", "https://www.perl.org/", "https://www.tcl-lang.org/",
    "https://en.wikipedia.org/wiki/Linux", "https://de.wikipedia.org/wiki/Berlin",
    "https://fr.wikipedia.org/wiki/Paris", "https://info.cern.ch/",
]

def rd(p):
    try:
        with open(p) as f: return f.read()
    except OSError: return ""

def kv(t):
    d = {}
    for ln in t.splitlines():
        s = ln.split()
        if len(s) >= 2 and s[1].isdigit(): d[s[0].rstrip(":")] = int(s[1])
    return d

def cg_of(pid):
    for ln in rd(f"/proc/{pid}/cgroup").splitlines():
        if ln.startswith("0::"): return "/sys/fs/cgroup" + ln[3:].strip()
    return None

def probe(u):
    try:
        r = subprocess.run([BIN, "--headless", u], stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL, timeout=8)
        return (u, r.returncode == 0)
    except subprocess.TimeoutExpired:
        return (u, False)
def run_n(urls, hold_ms=30000, wait_s=12.0):
    n = len(urls)
    unit = f"kirginc-m{n}-{os.getpid()}.scope"
    sh = 'b="$1"; h="$2"; shift 2; for u in "$@"; do "$b" --bench-hold-ms "$h" "$u" >/dev/null 2>&1 & done; exec sleep 45'
    p = subprocess.Popen(["systemd-run", "--user", "--scope", "-q", "-p", "MemoryAccounting=yes",
                          f"--unit={unit}", "--", "/bin/sh", "-c", sh, "_", BIN, str(hold_ms), *urls],
                         stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    cg, t0 = None, time.monotonic()
    while time.monotonic() - t0 < 2.0 and p.poll() is None:
        c = cg_of(p.pid)
        if c and unit in c: cg = c; break
        time.sleep(0.02)
    time.sleep(wait_s)
    pids = [int(x) for x in rd(f"{cg}/cgroup.procs").split() if x.isdigit()] if cg else []
    tot = {"pss": 0, "pd": 0, "sd": 0, "sw": 0, "hwm": 0, "pte": 0}
    kr_n, slp_pss, thr_max, fds0 = 0, 0, 0, []
    for pid in pids:
        comm = rd(f"/proc/{pid}/comm").strip()
        sm, st = kv(rd(f"/proc/{pid}/smaps_rollup")), kv(rd(f"/proc/{pid}/status"))
        if comm == "kirginc-reader":
            kr_n += 1
            for k, name in (("pss","Pss"),("pd","Private_Dirty"),("sd","Shared_Dirty"),("sw","SwapPss")):
                tot[k] += sm.get(name, 0)
            tot["hwm"] += st.get("VmHWM", 0); tot["pte"] += st.get("VmPTE", 0)
            thr_max = max(thr_max, st.get("Threads", 0))
            if not fds0:
                try: fds0 = [os.readlink(f"/proc/{pid}/fd/{x}") for x in os.listdir(f"/proc/{pid}/fd")]
                except OSError: pass
        elif comm == "sleep":
            slp_pss = sm.get("Pss", 0)
    mr = kv(rd(f"{cg}/memory.stat")) if cg else {}
    ms = {k: mr.get(k, 0) // 1024 for k in ("pagetables","kernel_stack","slab","sock","anon","file","shmem")}
    sw_s = rd(f"{cg}/memory.swap.current").strip() if cg else ""
    k4 = sum(ms[k] for k in ("pagetables","kernel_stack","slab","sock"))
    for sig in (signal.SIGTERM, signal.SIGKILL):
        al = [int(x) for x in rd(f"{cg}/cgroup.procs").split() if x.isdigit()] if cg else []
        if not al: break
        for pid in al:
            try: os.kill(pid, sig)
            except OSError: pass
        if sig == signal.SIGTERM:
            try: p.wait(timeout=1.5)
            except subprocess.TimeoutExpired: pass
    try: p.wait(timeout=0.5)
    except subprocess.TimeoutExpired: pass
    return {"req": n, "alive": kr_n, "thr_max": thr_max, "cg_ok": cg is not None,
            "tot_kib": tot, "ms_kib": ms, "k4_kib": k4, "sleep_pss_kib": slp_pss,
            "cg_swap_kib": int(sw_s)//1024 if sw_s.isdigit() else 0, "fds_sample": fds0, "urls": urls}

def main():
    with concurrent.futures.ThreadPoolExecutor(8) as ex:
        res = list(ex.map(probe, CANDS))
    ok = [u for u, good in res if good][:30]
    bad = [u for u, good in res if not good]
    print(f"Erisilebilir: {len(ok)}/30 (basarisiz: {len(bad)})")
    if bad: print("  BASARISIZ:", ", ".join(bad[:10]))
    out = {"urls": ok, "bad": bad, "runs": {}}
    for n, w in ((1, 5.0), (10, 9.0), (30, 14.0)):
        if len(ok) < n: break
        r = run_n(ok[:n], hold_ms=35000, wait_s=w)
        out["runs"][str(n)] = r
        t, m = r["tot_kib"], r["ms_kib"]
        print(f"=== N={n} (alive={r['alive']}/{n}, thr={r['thr_max']}, cg_ok={r['cg_ok']}, sleep_pss={r['sleep_pss_kib']} KiB) ===")
        print(f"  PSS={t['pss']} KiB ({t['pss']/1024:.2f} MiB) | PD={t['pd']} KiB | HWM={t['hwm']} KiB | SwapPss={t['sw']} | cgSwap={r['cg_swap_kib']}")
        print(f"  k4={r['k4_kib']} KiB (pt={m['pagetables']} kstk={m['kernel_stack']} slab={m['slab']} sock={m['sock']}) | anon={m['anon']} file={m['file']}")
        print(f"  PSS+k4={t['pss']+r['k4_kib']} KiB ({(t['pss']+r['k4_kib'])/1024:.2f} MiB) | fds={r['fds_sample']}")
    if "1" in out["runs"] and "30" in out["runs"] and out["runs"]["30"]["alive"] == 30:
        r1, r30 = out["runs"]["1"]["tot_kib"], out["runs"]["30"]["tot_kib"]
        print(f"MARJINAL (N30-N1)/29 -> PSS: {(r30['pss']-r1['pss'])/29:.1f} KiB/s | PD: {(r30['pd']-r1['pd'])/29:.1f} KiB/s")
    os.makedirs("bench/results", exist_ok=True)
    with open("bench/results/multi_n30.json", "w") as f: json.dump(out, f, indent=2)
    print("JSON -> bench/results/multi_n30.json")

if __name__ == "__main__": main()
