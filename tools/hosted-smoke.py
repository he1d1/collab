"""Opt-in production smoke test with disposable repositories.

Allow a verified DNS answer as the TCP destination while retaining the
normal WSS hostname, SNI, certificate checks and signed peer descriptions.
"""
import asyncio
import os
from pathlib import Path
import sys
from websockets.asyncio.client import connect
from websockets.asyncio.server import serve
from websockets.exceptions import ConnectionClosed


async def proxy(local):
    async def forward(a,b):
        async for msg in a:
            await b.send(msg)
    try:
        async with connect("wss://collab.heidi.codes", host=sys.argv[1], port=443,
                           proxy=None, compression=None, close_timeout=1) as remote:
            tasks = [asyncio.create_task(forward(a,b)) for a,b in ((local,remote),(remote,local))]
            done, pending = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
            for task in pending:
                task.cancel()
            await asyncio.gather(*tasks, return_exceptions=True)
    except ConnectionClosed:
        pass


async def main():
    async with serve(proxy,"127.0.0.1",0) as listener:
        os.environ["TEST_SIGNAL"] = "ws://127.0.0.1:" + str(listener.sockets[0].getsockname()[1])
        proc = await asyncio.create_subprocess_exec(sys.executable, "tests/background.py")
        assert await proc.wait() == 0


if __name__ == "__main__":
    asyncio.run(main())
