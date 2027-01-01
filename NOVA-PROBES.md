# GameSir Nova receiver disconnect

Use one controller for testing. The normal path needs no flag. It targets the
active XInput receiver `3537:1098` with all three interfaces claimed. Interface
2 must advertise vendor page `FF7A`, 64 one-byte input fields and 64 one-byte
output fields without report IDs. The idle receiver is `3537:2106`.

## Console retest

1. Start AnyPad with no probe flags. Sign in, connect and verify one menu step
   per D-pad tap. Enter Rest Mode, wake and sign in. Check that the web menu
   and a single pad return without reloading the payload.
2. Choose **Turn Off Device** on the console. Check that the virtual pad
   disappears and the menu shows standby while the receiver stays linked.
   Look for `1 min verified` in the log. Leave the pad untouched for 80 seconds.
3. Check the controller LED and the receiver transition to `2106`. A prior
   hardware test took about 61.5 seconds. Virtual removal or a changed player
   LED alone cannot confirm radio shutdown.
4. Tap Home to reconnect. Verify `1098`, working controls, and
   `verified 10 min, recovery record cleared`. Repeat with **Disconnect** on
   the web page. Repeat once more and tap Home before the minute expires to
   check early recovery.
5. With Bluetooth enabled, test rumble and lights, disconnect that pad, and
   tap PS to reconnect. Check that another pad keeps its slot.

The timer write requires two matching device identities, two valid F5 reads
showing an enabled ten-minute timer, and a saved recovery record. AnyPad
verifies the one-minute setting and requests stream stop and zero rumble.
If the receiver stays active, recovery starts after 80 seconds or on early
reconnect. Otherwise the same device must reconnect for recovery. Keep
`/data/anypad/nova_restore` private and intact until recovery succeeds.
If verification fails, reconnect the same controller and check the timer
before testing again.

## One-shot options

Write one value to `/data/anypad/nova_probe` before disconnecting the Nova.
Check that the file was consumed. An invalid option skips the experiment.
A pending recovery takes priority.

| Value | Action |
| --- | --- |
| `virtual` | Skip vendor sleep and USB experiments for this disconnect |
| `read` | Check descriptors and query F5, 01 01 and 26 without setting the timer |
| `sleep1` | Request the normal one-minute idle timer |
| `x360w` | Try the Xbox wireless output followed by rumble stop |
| `wake-clear` | Briefly clear and restore remote wake if enabled and supported |
| `config0`, `config0-5s` | Deconfigure for 250 ms or 5 s, restore and restart the reader |
| `sleep1-x360w`, `sleep1-config0`, `sleep1-config0-5s` | Require verified sleep first, then try the indicated action |

Previous standalone Xbox and short deconfiguration tests did not power off
the controller. Faster shutdown remains unverified. Home input pauses during
deconfiguration. Wait for reader restart before tapping Home. If USB recovery
fails, replug the receiver and verify the ten-minute timer.

For Rest Mode diagnostics only, create `/data/anypad/rest_probe` before
launch. This records survival in `rest_probe.log` and skips normal controller
reinitialization. Remove the flag and restart for normal use.
