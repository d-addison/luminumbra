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
        start = body.index("StartServerDiscovery(")
        loop = body.index("while (executed < options.ticks)")
        poll = body.index("PollServerDiscovery(discovery, host.Population(), expected_hello)")
        # The world's own metadata supplies its name.
        self.assertRegex(body, r"StartServerDiscovery\(\s*options, "
                               r"runner\.Session\(\)->GetMetadata\(\)\.name, "
                               r"host\.port\(\), discovery\)")
        self.assertLess(start, loop)
        self.assertLess(loop, poll)
        self.assertLess(poll, body.index("runner.RunFixedTicks(1)"))

    def test_session_host_announces_its_reserved_places(self):
        body = read("luminumbra_server/modes/NetSession.cpp")
        body = body[body.index("int RunSessionHost("):body.index("int RunSessionJoin(")]
        start = body.index("StartServerDiscovery(")
        loop = body.index("while (ticks < options.ticks)")
        poll = body.index("PollServerDiscovery(discovery, runner.SessionPopulation(), hello)")
        self.assertLess(start, loop)
        self.assertLess(loop, poll)
        self.assertLess(poll, body.index("runner.RunFixedTicks(1)"))

    def test_reconnect_credentials_stay_out_of_discovery(self):
        library = [f"luminumbra_common/net/{name}{suffix}" for suffix in (".h", ".cpp")
                   for name in ("ServerDiscovery", "DirectoryService", "DirectoryExchange",
                                "DiscoveryHost", "DiscoverySocket", "ServerBrowser")]
        library.append("luminumbra_common/net/DirectoryMain.cpp")
        server = "luminumbra_server/modes/ServerDiscovery.cpp"
        for path in (*library, server, "luminumbra_server/modes/ServerDiscovery.h",
                     "luminumbra_server/DiscoveryOptions.h"):
            with self.subTest(path):
                # The session join types hold the credential, its proof and the resume record.
                self.assertNotRegex(read(path), r"Session(Join|Credential|Resume|Proof|Nonce)")
        for path in library:
            with self.subTest(path):
                self.assertNotRegex(read(path), r"LUMINUMBRA_CORE_|\bprintf\(")
        # Everything the server logs about discovery. Add a value only if it is public.
        logged = re.findall(r"LUMINUMBRA_CORE_\w+\((.*?)\);", read(server), re.S)
        values = {re.sub(r"\s+", " ", value).strip() for call in logged
                  for value in re.sub(r'"(?:[^"\\]|\\.)*"', "", call).split(",")} - {""}
        self.assertEqual(values, {
            "reason", "flags.announce_lan ? :", "flags.directory.empty() ? : flags.directory",
            "options.discovery.lan_port", "row.server.endpoint", "seen.empty() ? : seen"})

    def test_every_host_mode_listens_on_the_requested_address(self):
        for name, call in (("RuntimeTcpSlot", r"m_listener\.Listen\(options\.port, backlog, "),
                           ("NetTcp", r"listener\.Listen\(\s*options\.port,[^;{]*?\+ 1,\s*"),
                           ("Gns", r"transport->Listen\(client_port, "),
                           ("Steam", r"transport\.Listen\(options\.port, ")):
            with self.subTest(name):
                source = read(f"luminumbra_server/modes/{name}.cpp")
                self.assertRegex(source, call + r"options\.host\)")
        self.assertIn('std::string host = "127.0.0.1";',
                      read("luminumbra_server/ServerCliOptions.h"))

    def test_joiner_looks_for_a_server_only_when_asked(self):
        server = read("luminumbra_server/modes/SessionModes.cpp")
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
