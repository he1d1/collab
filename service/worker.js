import page from "./index.html";

// GRT1 wire protocol, shared with tools/rendezvous.py. Keep introductions
// in memory only. A restarted instance drops sockets and clients retry.
export class Rendezvous {
  constructor() {
    this.rooms = new Map();
    this.active = 0;
  }

  fetch() {
    if (this.active >= 1024) return new Response("Busy", {status: 503});
    const [client, socket] = Object.values(new WebSocketPair());
    socket.binaryType = "arraybuffer";
    socket.accept();
    this.active++;
    let room, role, remote, nonce, finished = false, stage = 0;
    let timer;
    const limit = ms => {
      clearTimeout(timer);
      timer = setTimeout(end, ms);
    };
    const end = () => {
      if (finished) return;
      finished = true;
      clearTimeout(timer);
      this.active--;
      if (this.rooms.get(room) === peer) this.rooms.delete(room);
      try { socket.close(1000); } catch {}
      remote?.end();
    };
    const peer = {
      socket, end,
      get role() { return role; },
      get nonce() { return nonce; },
      pair(other) {
        remote = other;
        stage = role ? 2 : 1;
        limit(25000);
        socket.send(other.nonce);
      },
      enable() { stage = 1; }
    };
    limit(5000);
    socket.addEventListener("close", end);
    socket.addEventListener("error", end);
    socket.addEventListener("message", ({data}) => {
      if (finished) return;
      try {
        if (!(data instanceof ArrayBuffer)) return end();
        const b = new Uint8Array(data);
        if (!room) {
          if (b.length !== 69 || String.fromCharCode(...b.subarray(0,4)) !== "GRT1" || b[4] > 1)
            return end();
          role = b[4];
          room = String.fromCharCode(...b.subarray(5,37));
          nonce = b.slice(37);
          const waiting = this.rooms.get(room);
          if (!waiting) {
            this.rooms.set(room, peer);
            limit(65000);
            return;
          }
          if (waiting.role === role) return end();
          this.rooms.delete(room);
          peer.pair(waiting);
          waiting.pair(peer);
        } else {
          if (stage !== 1 || b.length < 65 || b.length > 65600) return end();
          stage = 3;
          if (!role) remote.enable();
          remote.socket.send(data);
        }
      } catch { end(); }
    });
    return new Response(null, {status: 101, webSocket: client});
  }
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    if (request.method !== "GET" && request.method !== "HEAD")
      return new Response(null, {status: 405});
    if (url.pathname === "/install.sh" && !url.search) {
      return Response.redirect("https://github.com/he1d1/collab/releases/download/v0.19.0-preview.2/install.sh", 302);
    }
    if (url.pathname === "/" && request.headers.get("Upgrade")?.toLowerCase() === "websocket") {
      if (request.headers.has("Origin") || url.search)
        return new Response(null, {status: 403});
      return env.SIGNAL.get(env.SIGNAL.idFromName("v1")).fetch(request);
    }
    if (!["/","/join"].includes(url.pathname)) return new Response("Not found", {status:404});
    return new Response(page, {headers: {
      "Content-Type": "text/html; charset=utf-8", "Cache-Control": "no-store",
      "Referrer-Policy": "no-referrer", "X-Content-Type-Options": "nosniff",
      "Content-Security-Policy": "default-src 'none'; style-src 'unsafe-inline'; script-src 'unsafe-inline'; base-uri 'none'; frame-ancestors 'none'; form-action 'none'"
    }});
  }
};
