"""Gitrope connection setup only. Match one pair, pass two signed SDPs, close."""
import argparse
import asyncio
import ssl
from websockets.asyncio.server import serve
from websockets.exceptions import ConnectionClosed

LIMIT = 65536 + 64
waiting = {}


async def binary(ws, minimum, maximum):
    data = await ws.recv()
    if not isinstance(data, bytes) or not minimum <= len(data) <= maximum:
        raise ValueError("invalid setup message")
    return data


async def introduce(first, second):
    (a, nonce_a), (b, nonce_b) = first, second
    await a.send(nonce_b)
    await b.send(nonce_a)
    await b.send(await binary(a, 65, LIMIT))
    await a.send(await binary(b, 65, LIMIT))
    # The offerer closes signaling after receiving the answer. Never forward
    # any further messages, even if an endpoint tries to keep sending.
    await a.wait_closed()


async def handle(ws):
    try:
        async with asyncio.timeout(5):
            hello = await binary(ws, 69, 69)
        if hello[:4] != b"GRT1" or hello[4] > 1:
            return
        side, room, nonce = hello[4], hello[5:37], hello[37:]
        peer = (ws, nonce)
        if room not in waiting:
            if len(waiting) >= 1024:
                return
            waiting[room] = (side, peer)
            try:
                async with asyncio.timeout(65):
                    await ws.wait_closed()
            finally:
                if room in waiting and waiting[room][1] is peer:
                    del waiting[room]
            return
        other, partner = waiting[room]
        if other == side:
            return
        del waiting[room]
        first, second = (partner, peer) if side else (peer, partner)
        try:
            async with asyncio.timeout(25):
                await introduce(first, second)
        finally:
            await partner[0].close()
    except (TimeoutError, ValueError, ConnectionClosed):
        return


async def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8765)
    parser.add_argument("--cert")
    parser.add_argument("--key")
    args = parser.parse_args()
    tls = None
    if args.cert or args.key:
        if not (args.cert and args.key):
            parser.error("supply both --cert and --key")
        tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls.load_cert_chain(args.cert, args.key)
    elif args.host not in ("localhost", "127.0.0.1", "::1"):
        parser.error("use TLS for a public listener")
    async with serve(handle, args.host, args.port, ssl=tls, compression=None,
                     max_size=LIMIT, max_queue=3, close_timeout=2) as server:
        print("listening", server.sockets[0].getsockname()[1], flush=True)
        await server.serve_forever()


if __name__ == "__main__":
    asyncio.run(main())
