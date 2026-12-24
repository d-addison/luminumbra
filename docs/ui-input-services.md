# UI focus and input services {#ui-input-services}

`UiInputService` owns a stack of registered contexts. Each context declares its input consumer, cursor mode and text-entry state. It requires no window, UI toolkit or game screen. A host can register an engine panel as the only context. An empty stack yields a visible cursor and accepts no input.

Create a `ScopedInputContext` with a lifetime shorter than the service, then call `Focus(context.Id())` on open. Focusing a known context moves it to the top without duplicating it. `Back()` pops a layer and preserves the root. `Unfocus(id)` hides a registered layer for reuse. Destruction removes that registration even if another screen covers it. A stale handle or a registration beyond capacity cannot displace the focused context.

`UiInputRouter` adapts the existing host to the stack. The developer console retains a registration across opens. Pause registers for the lifetime of the pause menu. RmlUi still owns its document history, so Back in a pause submenu returns to pause first. Closing a console opened from pause restores pause. Returning to the world restores relative mouse capture. Other screens continue to report their existing interaction state to the router.

## Callback matrix {#ui-input-callback-matrix}

The rows match `UiInputIntegration.CallbackMatrix` in `test/client/ui_input_service_test.cpp`. Key means an ordinary key press. Pointer covers button presses, motion and wheel input. Navigation covers keyboard and controller focus. Developer routes to ImGui or the developer panel. Unfocused and Ignore discard the event.

| Context | Key | Character | Pointer | Navigation | Cursor captured |
| --- | --- | --- | --- | --- | --- |
| Gameplay | Gameplay | Unfocused | Gameplay | Gameplay | Yes |
| Text entry | RmlUi | RmlUi | RmlUi | RmlUi | No |
| Menu | RmlUi | RmlUi | RmlUi | RmlUi | No |
| Pause | RmlUi | RmlUi | RmlUi | RmlUi | No |
| Console | Developer | Developer | Developer | Developer | No |
| ImGui text | Developer | Developer | Developer | Developer | No |
| Tools | Developer | Developer | Developer | Developer | No |
| Free camera | FreeCamera | Unfocused | FreeCamera | FreeCamera | Yes |
| Unfocused | Ignore | Unfocused | Unfocused | Unfocused | No |

Binding capture has priority over shortcuts. Text entry suppresses printable toggle chords and ordinary developer and window shortcuts. A nonprinting console toggle such as F1 remains available. Consuming a shortcut masks its key from gameplay polling until release. Free camera controls move the view and take a screenshot without feeding body movement or jump.

The host samples the controller once. D-pad, A, right bumper and B correspond to arrows, Enter, Tab and Back. A held button cannot confirm a newly opened menu. Escape and B address the top interaction. A changed focus revision invalidates any gameplay frame sampled before that change.

## Release and settings {#ui-input-release}

A focus change, window focus loss, framebuffer resize or content-scale change releases held controls, clears queued gameplay input and resets relative motion. A key or button held through several changes produces one release. Gameplay waits for a physical release and a fresh press. Release callbacks can still clear state in a previous consumer. Only the window adapter applies the effective cursor mode.

`UiInputService::Settings()` provides effective sensitivity, vertical inversion, UI and text scale, and monitor scale on both axes. The host refreshes the snapshot on configuration changes. Vertical inversion defaults to off and can be set by the host. RmlUi computes density from logical window size and UI scale. Applying the monitor scale again would double-scale high-DPI windows. ImGui uses the combined UI and text scale.

For the native capture pass, compare a standard window, an ultrawide window and a high-DPI display. Check that the visible pointer and focused control align on pause and in the console, that text remains readable after a resize, and that Back restores the previous highlight and then captured play. Check for neutral movement and no camera jump after switching windows.
