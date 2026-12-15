// SPDX-License-Identifier: GPL-3.0-only
using System.Runtime.InteropServices;
using TextFix.Core;
using TextFix.Interop;

namespace TextFix.Editing;

/// <summary>
/// Synthesised key chords. Two details matter more than the rest:
///
/// 1. The hotkey's own modifiers are still physically down when the handler runs. Sending Ctrl+C
///    on top of a held Alt produces Ctrl+Alt+C, which is a different command in most editors, so
///    every held modifier is released first.
/// 2. SendInput cannot reach a window owned by a process at a higher integrity level. That shows
///    up as a zero return with ERROR_ACCESS_DENIED, and it is worth telling the user about rather
///    than leaving them with a hotkey that silently does nothing in one app.
/// </summary>
internal static unsafe class Keystrokes
{
    private const int ErrorAccessDenied = 5;

    /// <summary>
    /// Time given to the target app to process the modifier release before the chord arrives.
    /// Without a gap, fast apps occasionally see the chord while they still believe Alt is down.
    /// </summary>
    internal const int ModifierSettleMs = 12;

    /// <summary>
    /// Time given to the target app between two chords that depend on each other, such as the
    /// Ctrl+A that must take effect before the Ctrl+C that reads its result.
    /// </summary>
    internal const int ChordSettleMs = 20;

    /// <summary>Widened settle and per-event delay used for the one retry of a failed read.</summary>
    internal const int SlowChordSettleMs = 90;

    internal const int SlowKeyEventDelayMs = 12;

    /// <summary>
    /// The longest time to wait for the user to let go of the hotkey before the first chord.
    /// </summary>
    internal const int HotkeyReleaseWaitMs = 600;

    /// <summary>
    /// Waits until no keyboard key is down, for at most <paramref name="timeoutMs"/>.
    ///
    /// The hotkey is still down when the handler runs. <see cref="ReleaseHeldModifiers"/> can
    /// only tell Windows that the modifiers are up, and that has two bad results while the keys
    /// are held: the letter of the hotkey repeats and, with its modifiers gone, is typed into the
    /// field; and a modifier that the user lifts in the middle of a chord takes the Ctrl of the
    /// chord with it, so a plain "c" replaces the selection. To wait for the fingers is the only
    /// sure cure. A key that is tapped, such as F13 from a VIA board, is up already and costs
    /// nothing.
    ///
    /// Returns false when a key that types is still down after the limit. The caller must not
    /// send a chord then: the release of the modifiers would let the held key type into the
    /// field. With only modifiers or lock keys down, the old method is safe and the result is
    /// true.
    /// </summary>
    internal static bool WaitForKeysUp(int timeoutMs)
    {
        long deadline = Environment.TickCount64 + timeoutMs;
        while (AnyKeyDown())
        {
            if (Environment.TickCount64 >= deadline)
            {
                bool typing = TypingKeyDown();
                Log.Debug("A key was still down after " + timeoutMs + " ms"
                    + (typing ? "; it types, so no chord is sent" : "; sending the chord anyway"));
                return !typing;
            }
            Thread.Sleep(5);
        }
        return true;
    }

    /// <summary>
    /// True for a key that types a character, moves the caret or runs a command when it repeats.
    /// Not the modifiers, the lock keys or the IME keys: those can stay down and type nothing.
    /// </summary>
    private static bool IsTypingKey(int vk) =>
        vk is 0x08 or 0x09 or 0x0D or 0x1B
            or (>= 0x20 and <= 0x5A) or (>= 0x60 and <= 0x87)
            or (>= 0xBA and <= 0xC0) or (>= 0xDB and <= 0xDF) or 0xE2;

    private static bool TypingKeyDown()
    {
        for (int vk = 0x08; vk <= 0xFE; vk++)
        {
            if (IsTypingKey(vk) && (Win32.GetAsyncKeyState(vk) & 0x8000) != 0) return true;
        }
        return false;
    }

    private static bool AnyKeyDown()
    {
        // 0x08 is the first keyboard key. The codes below it are the mouse buttons.
        for (int vk = 0x08; vk <= 0xFE; vk++)
        {
            if ((Win32.GetAsyncKeyState(vk) & 0x8000) != 0) return true;
        }
        return false;
    }

    /// <summary>
    /// Sends the Right arrow, which puts the caret at the end of a selection and selects
    /// nothing. Used when Ctrl+A selected a whole field and nothing was pasted over it: with all
    /// the text still selected, the next key the user types would replace it. The caller waits
    /// for the keys of the hotkey and checks the focus (see TextTarget.CollapseSelection).
    /// </summary>
    internal static void CollapseSelection()
    {
        if (ReleaseHeldModifiers()) Thread.Sleep(ModifierSettleMs);
        Span<INPUT> tap = [KeyEvent(VK.RIGHT, up: false), KeyEvent(VK.RIGHT, up: true)];
        bool blocked = LastSendBlocked;
        Send(tap);
        LastSendBlocked = blocked;
    }

    /// <summary>
    /// Posts the Right arrow to one control. SendInput types into the window that has the focus,
    /// so this is the way to a control that lost it: its field must not stay fully selected
    /// until the user comes back and types.
    /// </summary>
    internal static void PostRightArrow(nint control)
    {
        // lParam: a repeat count of 1, the scan code and the extended-key flag. The key-up
        // message has the two transition flags too.
        nint down = 1 | ((nint)Win32.MapVirtualKey(VK.RIGHT, 0) << 16) | (1 << 24);
        Win32.PostMessage(control, WM.KEYDOWN, VK.RIGHT, down);
        Win32.PostMessage(control, WM.KEYUP, VK.RIGHT, down | unchecked((nint)0xC0000000u));
    }

    private static readonly int[] ModifierKeys =
    [
        VK.LCONTROL, VK.RCONTROL, VK.LMENU, VK.RMENU, VK.LSHIFT, VK.RSHIFT, VK.LWIN, VK.RWIN,
    ];

    /// <summary>Releases any modifier the user is physically holding. Returns true if it sent anything.</summary>
    internal static bool ReleaseHeldModifiers()
    {
        Span<INPUT> inputs = stackalloc INPUT[ModifierKeys.Length];
        int count = 0;
        foreach (int vk in ModifierKeys)
        {
            if ((Win32.GetAsyncKeyState(vk) & 0x8000) == 0) continue;
            inputs[count++] = KeyEvent((ushort)vk, up: true);
        }
        if (count == 0) return false;
        // Logged because a modifier still being down mid-fix is the signature of a held hotkey
        // re-asserting itself through auto-repeat, which is worth being able to see in a log.
        Log.Debug("Released " + count + " held modifier(s) before sending a chord");
        Send(inputs[..count]);
        return true;
    }

    /// <summary>
    /// Pause between the individual key events of one chord, or 0 to send the chord as a single
    /// atomic SendInput batch.
    ///
    /// One batch looks like the obviously correct choice and is not: hosts that sample the
    /// keyboard on their own schedule rather than per message can see a chord delivered in a
    /// single tick with the modifier not yet applied, and simply drop it. Telegram Desktop does
    /// exactly this with Ctrl+A. Set from keyEventDelayMs in config.json, which defaults to 12.
    /// </summary>
    internal static int KeyEventDelayMs { get; set; } = 12;

    /// <summary>
    /// Sends Ctrl plus one key, for example Ctrl+C, after clearing any modifier the user is
    /// holding. Pass <paramref name="eventDelayMsOverride"/> to spread this one chord out further
    /// than the configured default.
    /// </summary>
    internal static bool SendCtrlChord(ushort key, int? eventDelayMsOverride = null)
    {
        // Checked before *every* chord rather than once per fix, because a physically held key
        // keeps re-asserting itself: Windows auto-repeats a held modifier after roughly 250 ms, so
        // the modifiers released at the start of a fix are down again by the time a chord goes out
        // a few hundred milliseconds later. That turned the whole-field Ctrl+A into Ctrl+Alt+A for
        // anyone who holds their hotkey for longer than an instant, which selects nothing.
        if (ReleaseHeldModifiers()) Thread.Sleep(ModifierSettleMs);

        Span<INPUT> chord =
        [
            KeyEvent(VK.CONTROL, up: false),
            KeyEvent(key, up: false),
            KeyEvent(key, up: true),
            KeyEvent(VK.CONTROL, up: true),
        ];
        int delay = eventDelayMsOverride ?? KeyEventDelayMs;
        if (delay <= 0)
        {
            if (Send(chord)) return true;
            ReleaseChord(key);
            return false;
        }

        Span<INPUT> single = stackalloc INPUT[1];
        for (int i = 0; i < chord.Length; i++)
        {
            single[0] = chord[i];
            if (!Send(single))
            {
                if (i > 0) ReleaseChord(key);
                return false;
            }
            if (i < chord.Length - 1) Thread.Sleep(delay);
        }
        return true;
    }

    /// <summary>
    /// A chord that failed part-way may have left Ctrl or its key down. With Ctrl down, every
    /// key the user types after that would arrive as a shortcut. Best effort: if the desktop
    /// refused the chord it may refuse this too, and there is nothing further to try.
    /// </summary>
    private static void ReleaseChord(ushort key)
    {
        bool blocked = LastSendBlocked;
        Span<INPUT> up = [KeyEvent(key, up: true), KeyEvent(VK.CONTROL, up: true)];
        Send(up);
        LastSendBlocked = blocked;
    }

    private static INPUT KeyEvent(ushort vk, bool up)
    {
        uint flags = up ? Win32.KEYEVENTF_KEYUP : 0;
        if (IsExtended(vk)) flags |= Win32.KEYEVENTF_EXTENDEDKEY;
        return new INPUT
        {
            type = Win32.INPUT_KEYBOARD,
            U = new INPUTUNION
            {
                ki = new KEYBDINPUT
                {
                    wVk = vk,
                    // Filled in even though the virtual key is authoritative: a few hosts read the
                    // scan code instead, and an empty one makes their key handling misbehave.
                    wScan = (ushort)Win32.MapVirtualKey(vk, 0),
                    dwFlags = flags,
                    time = 0,
                    dwExtraInfo = 0,
                },
            },
        };
    }

    // The arrow keys are extended keys. Without the flag, a host that reads the scan code sees
    // the numeric keypad.
    private static bool IsExtended(ushort vk) =>
        vk is VK.RCONTROL or VK.RMENU or VK.LWIN or VK.RWIN or VK.RIGHT;

    private static bool Send(Span<INPUT> inputs)
    {
        fixed (INPUT* pointer = inputs)
        {
            uint sent = Win32.SendInput((uint)inputs.Length, pointer, sizeof(INPUT));
            if (sent == (uint)inputs.Length) return true;
            int error = Marshal.GetLastWin32Error();
            LastSendBlocked = error == ErrorAccessDenied;
            Log.Warn("SendInput delivered " + sent + " of " + inputs.Length + " events (error " + error + ")");
            return false;
        }
    }

    /// <summary>
    /// True when the last failure was Windows refusing to inject into a higher-integrity window,
    /// which is the one SendInput failure with a useful explanation for the user.
    /// </summary>
    internal static bool LastSendBlocked { get; private set; }

    internal static void ClearSendBlocked() => LastSendBlocked = false;
}
