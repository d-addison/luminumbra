"""Keep server discovery connected to the server tick loop and the client frame loop.

ServerDiscoveryProcesses covers the server's behaviour. The client has no browser screen in
this repository, so its hookup is checked in the source."""

from pathlib import Path
import re
import unittest


SOURCE = Path(__file__).resolve().parents[2] / "src"


def read(relative):
    text = (SOURCE / relative).read_text(encoding="utf-8")
    return re.sub(r"//[^\n]*", "", text)


class ServerDiscoveryWiring(unittest.TestCase):
    def test_host_starts_discovery_and_polls_it_every_tick(self):
        host = read("luminumbra_server/modes/NetRuntime.cpp")
        body = host[host.index("int RunNetHostServerMode("):]
        start = body.index("StartServerDiscovery(options, host.port(), discovery)")
        loop = body.index("while (executed < options.ticks)")
        poll = body.index("PollServerDiscovery(discovery, slots, expected_hello)")
        self.assertLess(start, loop)
        self.assertLess(loop, poll)
        self.assertLess(poll, body.index("runner.RunFixedTicks(1)"))

    def test_joiner_looks_for_a_server_only_when_asked(self):
        server = read("luminumbra_server/main_server.cpp")
        self.assertRegex(server, r"options\.discovery\.find_lan_server\s*&&\s*!FindLanServer\("
                                 r"options\)\)\s*return 1;\s*return RunNetJoin\(options\);")

    def test_client_polls_one_browser_and_gives_it_to_the_ui(self):
        client = read("luminumbra_client/main_client.cpp")
        self.assertEqual(client.count("Net::ServerBrowser serverBrowser;"), 1)
        self.assertEqual(client.count("serverBrowser.Poll("), 1)
        frame = client.index("scenario_runner->onLoopTop()")
        poll = client.index("serverBrowser.Poll(")
        self.assertLess(frame, poll)
        self.assertLess(poll, client.index("_rb_poll_t0", frame))
        self.assertRegex(client, r"g_uiManager->SetServerBrowser\(\s*\[&\][^{]*"
                                 r"\{ return serverBrowser; \}")
        manager = read("luminumbra_client/ui/Rml_UIManager.h")
        for key in ("kServerBrowser", "kServerIdentity"):
            self.assertIn(f"m_actions.Set(GameUi::{key}, ", manager)

    def test_client_never_starts_the_browser_itself(self):
        # A screen starts it when the player opens it.
        self.assertNotIn("serverBrowser.Start(", read("luminumbra_client/main_client.cpp"))


if __name__ == "__main__":
    unittest.main()
