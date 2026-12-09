"""Headless regression coverage for authoring session and extension cleanup."""
import importlib.util
from pathlib import Path
import subprocess
import sys
from types import ModuleType, SimpleNamespace as NS
import unittest
from unittest.mock import MagicMock, Mock, call, patch


EXTENSION = Path(__file__).resolve().parents[1] / "extension"


class SessionCleanup(unittest.TestCase):
    def setUp(self):
        self.bpy = MagicMock()
        self.bpy.app.version = (5, 2, 4)
        self.bpy.types.Operator = type("Operator", (), {})
        self.bpy.types.Panel = type("Panel", (), {})
        self.bpy.types.Scene = type("Scene", (), {})
        self.bpy.app.handlers.persistent = lambda function: function
        self.viewport = Mock()
        package = ModuleType("session_cleanup_test")
        package.__path__ = [str(EXTENSION)]
        modules = {package.__name__: package,
                   "bpy": self.bpy,
                   "bpy.app": self.bpy.app,
                   "bpy.app.handlers": self.bpy.app.handlers,
                   package.__name__ + ".blender_asset": NS(
                       assign_ids=Mock(), capture=Mock(), validate_collection=Mock()),
                   package.__name__ + ".viewport_engine": self.viewport}
        patched = patch.dict(sys.modules, modules)
        patched.start()
        self.addCleanup(patched.stop)
        spec = importlib.util.spec_from_file_location(
            package.__name__, EXTENSION / "__init__.py",
            submodule_search_locations=package.__path__)
        self.extension = importlib.util.module_from_spec(spec)
        sys.modules[package.__name__] = self.extension
        spec.loader.exec_module(self.extension)

    def session(self):
        session = object.__new__(self.extension.Session)
        session.process = Mock()
        session.log = Mock()
        session.state = NS(revision=7)
        session.write_guard = Mock()
        return session

    @staticmethod
    def timeout():
        return subprocess.TimeoutExpired("geometry worker", 0.3)

    def test_close_stdin_errors_and_wait_timeouts(self):
        for error_type in (None, BrokenPipeError, OSError, ValueError):
            for timeouts in range(4):
                for guard_error in (None, OSError("guard unavailable")):
                    with self.subTest(error=error_type, timeouts=timeouts,
                                      guard_error=guard_error):
                        session = self.session()
                        session.process.stdin.close.side_effect = (
                            error_type("pipe closed") if error_type else None)
                        session.write_guard.side_effect = guard_error
                        session.process.wait.side_effect = [self.timeout() for _ in range(timeouts)] + [0]
                        if timeouts == 3:
                            with self.assertRaises(subprocess.TimeoutExpired):
                                session.close()
                        else:
                            session.close()
                        self.assertEqual(session.state.revision, 8)
                        session.write_guard.assert_called_once_with()
                        session.process.stdin.close.assert_called_once_with()
                        self.assertEqual(session.process.wait.call_args_list,
                                         [call(timeout=0.3)] * min(timeouts + 1, 3))
                        self.assertEqual(session.process.terminate.call_count, int(timeouts >= 1))
                        self.assertEqual(session.process.kill.call_count, int(timeouts >= 2))
                        session.log.close.assert_called_once_with()

    def test_close_without_stdin(self):
        session = self.session()
        session.process.stdin = None
        session.close()
        session.process.wait.assert_called_once_with(timeout=0.3)
        session.process.terminate.assert_not_called()
        session.process.kill.assert_not_called()
        session.log.close.assert_called_once_with()

    def test_close_unexpected_errors_close_log_and_propagate(self):
        for stage in ("stdin", "first wait", "terminate", "second wait", "kill", "final wait"):
            with self.subTest(stage=stage):
                session = self.session()
                error = RuntimeError(stage)
                process = session.process
                expected = [call.stdin.close()]
                if stage == "stdin":
                    process.stdin.close.side_effect = error
                else:
                    expected.append(call.wait(timeout=0.3))  # short-wait: mock call records assert the cleanup policy; no process waits here
                    process.wait.side_effect = [error]
                    if stage != "first wait":
                        expected.append(call.terminate())
                        process.wait.side_effect = [self.timeout(), error]
                        if stage == "terminate":
                            process.terminate.side_effect = error
                        else:
                            expected.append(call.wait(timeout=0.3))  # short-wait: mock call records assert the cleanup policy; no process waits here
                            if stage != "second wait":
                                expected.append(call.kill())
                                process.wait.side_effect = [self.timeout(), self.timeout(), error]
                                if stage == "kill":
                                    process.kill.side_effect = error
                                else:
                                    expected.append(call.wait(timeout=0.3))  # short-wait: mock call records assert the cleanup policy; no process waits here
                with self.assertRaises(RuntimeError) as raised:
                    session.close()
                self.assertIs(raised.exception, error)
                self.assertEqual(process.mock_calls, expected)
                session.log.close.assert_called_once_with()

    def test_stop_clears_session_before_failed_close_and_is_idempotent(self):
        for error in (OSError("wait failed"), ValueError("wait failed"), self.timeout()):
            with self.subTest(error=error):
                session = self.session()
                session.process.wait.side_effect = (
                    [self.timeout(), self.timeout(), error]
                    if isinstance(error, subprocess.TimeoutExpired) else error)
                real_close = session.close

                def close():
                    self.assertIsNone(self.extension._session)
                    real_close()

                session.close = Mock(side_effect=close)
                self.extension._session = session
                with self.assertRaises(type(error)) as raised:
                    self.extension.stop()
                self.assertIs(raised.exception, error)
                self.assertIsNone(self.extension._session)
                self.extension.stop()
                session.close.assert_called_once_with()
                session.log.close.assert_called_once_with()

    def test_unregister_completes_teardown_after_failed_close(self):
        extension = self.extension
        properties = ("collection", "project", "python", "service", "toolchain", "auto", "prefab",
                      "preview_host", "preview_manifest", "generation")
        for error in (None, OSError("close failed"), self.timeout()):
            with self.subTest(error=error):
                session = Mock()
                session.close.side_effect = error
                extension._session = session
                for name in properties:
                    setattr(self.bpy.types.Scene, "lum_author_" + name, object())
                handlers = self.bpy.app.handlers
                other_handler = Mock()
                callbacks = (("load_pre", extension.file_changed),
                             ("depsgraph_update_post", extension.edited),
                             ("undo_post", extension.undone), ("redo_post", extension.undone))
                for name, callback in callbacks:
                    setattr(handlers, name, [other_handler, callback])
                self.bpy.app.timers.is_registered.return_value = True
                extension.blender_recipes.before_apply = extension.recipe_will_apply
                old_state = extension.blender_recipes.state
                order = Mock()
                order.attach_mock(self.viewport.unregister, "viewport")
                order.attach_mock(session.close, "close")
                order.attach_mock(self.bpy.app.timers.unregister, "timer")
                order.attach_mock(self.bpy.utils.unregister_class, "unregister_class")
                self.viewport.reset_mock()
                self.bpy.app.timers.reset_mock()
                self.bpy.utils.reset_mock()
                with patch.object(extension.blender_recipes, "reset_document",
                                  wraps=extension.blender_recipes.reset_document) as reset:
                    order.attach_mock(reset, "reset")
                    if error is None:
                        extension.unregister()
                    else:
                        with self.assertRaises(type(error)) as raised:
                            extension.unregister()
                        self.assertIs(raised.exception, error)
                    reset.assert_called_once_with()
                self.assertIsNot(extension.blender_recipes.state, old_state)
                self.assertIsNone(extension.blender_recipes.before_apply)
                self.assertIsNone(extension._session)
                self.viewport.unregister.assert_called_once_with()
                session.close.assert_called_once_with()
                self.bpy.app.timers.is_registered.assert_called_once_with(extension.timer)
                self.bpy.app.timers.unregister.assert_called_once_with(extension.timer)
                for name, callback in callbacks:
                    self.assertEqual(getattr(handlers, name), [other_handler])
                for name in properties:
                    self.assertFalse(hasattr(self.bpy.types.Scene, "lum_author_" + name))
                self.assertEqual(self.bpy.utils.unregister_class.call_args_list,
                                 [call(cls) for cls in reversed(extension.CLASSES)])
                self.assertEqual(order.mock_calls,
                                 [call.viewport(), call.close(), call.reset(), call.timer(extension.timer)]
                                 + [call.unregister_class(cls) for cls in reversed(extension.CLASSES)])


if __name__ == "__main__":
    unittest.main()
