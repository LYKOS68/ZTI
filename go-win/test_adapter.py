import asyncio
import unittest
from unittest.mock import patch
from pathlib import Path
import tempfile
import json
from jarvis_adapter import WindowsTools

class FakeProcess:
    returncode = 0
    async def communicate(self, payload=None):
        req = json.loads(payload)
        await asyncio.sleep(.01)
        return json.dumps({**{k:req[k] for k in ("id","tool","action")},
                           "status":"verified","model_calls":0}).encode(), b""

class AdapterTests(unittest.IsolatedAsyncioTestCase):
    async def test_no_permission_no_process(self):
        with tempfile.TemporaryDirectory() as d:
            bridge=WindowsTools(d,d)
            with patch("asyncio.create_subprocess_exec") as spawn:
                r=await bridge.call("mouse","move",{"x":1,"y":1})
                self.assertEqual(r["status"],"failed")
                spawn.assert_not_called()

    async def test_correlated_async_process(self):
        with tempfile.TemporaryDirectory() as d:
            bridge=WindowsTools(d,d,allowed={("ipc","ping")})
            async def spawn(*args,**kwargs):
                self.assertEqual(Path(args[0]).name,"zti-ipc.exe")
                return FakeProcess()
            with patch("asyncio.create_subprocess_exec",side_effect=spawn):
                rows=await asyncio.gather(bridge.call("ipc","ping",request_id="a"),
                                          bridge.call("ipc","ping",request_id="b"))
                self.assertEqual([x["id"] for x in rows],["a","b"])
                self.assertTrue(all(x["status"]=="verified" for x in rows))
    async def test_duplicate_active_id(self):
        with tempfile.TemporaryDirectory() as d:
            bridge=WindowsTools(d,d,allowed={("ipc","ping")})
            async def spawn(*_args,**_kwargs):
                return FakeProcess()
            with patch("asyncio.create_subprocess_exec",side_effect=spawn):
                task=asyncio.create_task(bridge.call("ipc","ping",request_id="a"))
                await asyncio.sleep(0)
                self.assertEqual((await bridge.call("ipc","ping",request_id="a"))["status"],"failed")
                self.assertEqual((await task)["status"],"verified")

if __name__=="__main__":
    unittest.main()
