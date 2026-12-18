# Test the Archer T2U preview

**Preview 12** uses the same driver as Preview 11. Keep the app and its
new radio helper together. For a quick check, send a small ZIP twice.
Then return a larger ZIP from the iPhone's Files app and compare it with
the original. If the phone says **Sent**, wait for **Saved** on Windows
before deleting anything. On a disconnect, check the receiving device
before starting another transfer. Windfall never resends automatically.
One 100 MiB send disconnected during testing. The latest retry change
still needs a repeat test with an iPhone. Keep a backup of important files.

See [Preview 12 tests](technical-guide.md#preview-12-connection-handling-and-speed)
for the measurements and limitations.

## Earlier live tests

On 14 December 2026 a tester sent one photo through **Share → AirDrop**
on an iPhone and confirmed it arrived on Windows. The inbox gained one
file. We did not inspect the private photo or compare its bytes.
The [technical guide](technical-guide.md#archer-t2u-on-windows) covers the test setup.

On 15 December 2026, Preview 4 found the iPhone but waited without an alert
appearing on the phone. With Preview 5, the tester received the file on the
iPhone and verified **7M4Q**. In a separate Preview 5 session, two 100-byte
files traveled from Windows to the phone and back with matching SHA-256
hashes. The third send failed. Preview 6 distinguished a refused connection
from a local capacity problem, and the tester saw connection refusals on
successive sends even with AirDrop visibility enabled.

Preview 7 starts fresh discovery on a new selection or **F5**. If the
receiver refuses a TCP connection, Windfall retries the same endpoint up
to seven times with a short delay. It never repeats the offer or the file
upload. The app still asks you to confirm the receiver and checks its
certificate again before the offer.

**Live Preview 7 test, 15 December 2026.** The tester confirmed that all
ten selected 100-byte files arrived on the iPhone in one Windows session.
Windows received ten individual returns. Five were copies of one earlier
test file and five were files 06–10. All ten SHA-256 hashes matched their
respective originals, covering six distinct files. This run measured small
transfers on one setup. Other adapters still need separate tests.

## Measuring transfer speed

Close other copies of Windfall first. Run **Measure speed.cmd** from the
extracted preview folder, or start `Windfall.exe --t2u --measure` from a
writable working directory. The app creates a fresh `Windfall-speed-*.csv`
there. It records completed transfers and interruptions during approved uploads.
The columns cover direction, item count, file and archive sizes, elapsed
time and consent wait in milliseconds, outcome and outgoing bytes written.
It omits names, contents, device identifiers and error text. Close Windfall to stop recording.
The usual launcher displays results without writing a log.

- **Sending** starts after the iPhone accepts and ends when Windfall reads
  the successful upload response. Preparation, discovery and approval
  time are excluded.
- **Confirming** means the PC has written the archive and is waiting for
  the receiver's answer. A failed send shows how far the PC got. Check the
  phone before retrying. Windfall never sends the same offer again on its own.
- For speed comparisons, use only rows with `outcome=completed`.
  `body_bytes_written` measures the sender's local progress. Some of those
  bytes may still be waiting to go over Wi-Fi when a connection closes.
  Failed uploads can report `pipe_closed`, `io`, `idle`, `response`, `radio_stopped` or `failed`.
- Preview 11 adds two send-only columns. `max_write_gap_ms` is the longest
  interval between completed local chunks, including the first write and
  the final flush or failed write. It excludes the wait for the receiver's
  reply. `request_flushed` is 1 if the final HTTP chunk and flush completed
  locally, or 0 if interrupted earlier. Both fields are empty on receive.
  A local flush cannot establish that a file arrived.
- **Receiving** measures from the start of the approved upload read until
  the files are saved. The log separately records how long the upload
  waited for consent. Data buffered during this wait can inflate the
  apparent receive speed, especially for small files.
- If receiving fails, `receive_incomplete` means the archive's end marker
  was never reached. `receive_after_trailer` means the marker was read but
  the transfer still failed. `body_bytes` counts bytes read before failure.
  Neither outcome counts as a saved file. Keep the original on the phone
  until the PC shows **Saved** and you have checked the copy.
- **MB/s** uses original file bytes divided by elapsed seconds and
  1,000,000. Compression can make this differ from the encoded body rate.
  Empty or sub-100 ms transfers get no speed estimate in the app.
- For a repeatable comparison, send an incompressible ZIP, return the exact
  file from Files on the iPhone, and compare both SHA-256 hashes. Record
  failures separately. Repeat with the same devices and distance.

## Start without changing the driver

Run the [build and simulation](technical-guide.md#run-the-simulation-first) first.
The two virtual radios communicate in memory. The second test uses a separate
Rust AirDrop implementation. It accepts files only on the simulated link and
sends the saved copies back over a new TLS connection. These tests bypass
real radio timing, USB initialization, Bluetooth and the iPhone.

For repeat testing, run **Test 10 round trips.cmd** or append
`--rounds 10` to the UsbCheck command in the technical guide. The first three checks
cover an interrupted transfer, a decline and a single file. The next ten
send two files each way on one running pair of simulated radios. UsbCheck
compares the returned names and bytes, stopping at the first failure.
It accepts 1 to 50 rounds. Starting the program ten times would reset the
connection pool each time and miss the original failure.

**Test large transfers.cmd** checks 10, 50 and 100 MiB. **Test 1 GiB.cmd**
checks 100 MiB, 500 MiB and 1 GiB. Allow at least 6 GiB free on the
temporary drive for the latter. Both use generated files on simulated
radios, interrupt a send, drop a final reply and compare SHA-256 hashes
after each round trip. Expect eight PASS messages in either run.

Use Windows x64. Only the Archer with USB ID `2357:011F` and the original
`netrtwlanu.inf` Wi-Fi driver is eligible for this switch. Leave Windows
security protections enabled. Windfall and the radio helper run as a normal
user. Only the interactive driver change needs administrator access.

| Read-only command | What to look for |
|---|---|
| `windfall-t2u.exe --probe` | `usbVisible` confirms the USB library sees the adapter. `ready` also requires WinUSB. Neither proves that the radio works. |
| `ArcherSetup.exe --check` | In Wi-Fi mode, the Archer must be disconnected and Windows must offer both driver choices. A restricted environment can prevent these queries. |

If either check fails, pause. Do not select an alternative device or force a
driver. Verify internet access on a separate adapter before proceeding.

## Physical test

If `--probe` already reports the correct Archer and `ready` is true, skip
the driver switch and start at step 3. To send a test file with an existing
working setup, go to [Sending from Windows](#sending-from-windows).

1. Stay at the PC with your iPhone. Close Windfall. Only proceed if you are
   comfortable with the reviewed, locally built [setup code](archer-radio.patch).
2. Run `ArcherSetup.exe` as administrator. Confirm the model and type `USB`
   only if the displayed device is correct. The Archer will stay in WinUSB
   mode until restored, including after a reboot. A USB interface identifier
   can remain registered after restoration.
3. Check that the tool confirmed access. Run `windfall-t2u.exe --probe`
   again. Run `windfall-t2u.exe --radio-check` to start the radio and test
   calibration without opening discovery. If it reports `calibrated`, launch
   `Windfall.exe --t2u` as a normal user. Use the matching helper in the same
   directory. No Linux bridge or radio service is used in this mode.
4. Enable Wi-Fi and Bluetooth on the iPhone. Open **Share → AirDrop** for
   a small non-sensitive photo. Watch for **Archer · AWDL sync detected**.
   Sync means the radio observed an AWDL peer. The PC still needs to appear
   in the AirDrop list. Select it and approve only the expected offer on the
   PC. Check the file in `Downloads\Windfall`.

## Sending from Windows

1. Turn on PC Bluetooth. Unlock the iPhone, enable Wi-Fi and Bluetooth,
   and choose **Everyone for 10 Minutes** in AirDrop.
2. In Windfall, choose a harmless text file. In the extracted preview,
   **Test sending to iPhone.cmd** opens Windfall with `Windfall-test.txt`
   selected. Close other copies before running that launcher.
3. Select your phone. Confirm the intended recipient on Windows and
   approve the transfer on the iPhone. The phone supplies its own name,
   so the name alone cannot prove its identity. Cancel if unsure.
4. Open the received file and check its contents. The bundled file has
   code **7M4Q**. Restore your usual AirDrop visibility when finished.

Preview 5 reconnects after confirmation and compares the receiver's
certificate with the one seen during discovery. This checks continuity.
It cannot establish who owns the device. If the certificate changes,
Windfall withholds the offer. If the phone does not respond to the offer
within 45 seconds, check its visibility and press **F5** to rediscover it.

| Message | What to do |
|---|---|
| PC Bluetooth is off | Turn on Bluetooth in Windows. Windfall checks for up to one minute. |
| Bluetooth is busy | Windows queued the broadcast. Press **F5** to retry with the current selection. |
| Bluetooth signal sent | Windows reported an active broadcast for eight seconds. This does not confirm that the iPhone received it. Keep the phone unlocked and press **F5** if necessary. |
| Archer · AWDL sync detected | The radio observed a nearby AWDL peer. Wait for a selectable device. |
| Bluetooth discovery stopped | Record the Windows error shown. Check PC Bluetooth and press **F5**. |
| Receiver discovery failed | Windfall could not open the initial connection. Keep the phone awake, press **F5** and wait for a fresh device listing. |
| Reconnecting to the confirmed receiver failed | The connection failed before the file offer. Check the receiver again when retrying. |
| All AirDrop connections are busy | Let any transfers finish before retrying. This is a local connection limit. |
| The connection to the local AirDrop helper closed | Check Files or Photos on the phone. Windfall refreshes discovery if the helper is still running. Select the phone again only if the file is missing. |
| Waiting for confirmation | The PC finished writing the request but hasn't confirmed delivery. Check the phone before starting a new transfer. |

The app never toggles PC Bluetooth. Choosing a file starts a short
discovery broadcast with no contact hashes. Clearing the selection or
closing the app cancels it. Retrying discovery does not transmit files.
The helper requests missing service and IPv6 records when a peer sends
its details in separate replies.

Keep enough free space for a temporary compressed copy of outgoing files.
Windfall prepares it before connecting so the upload can include its size
and the transfer ID used in the offer. The temporary file is opened for
deletion when closed. Closing Windfall stops the radio helper.

## Calibration troubleshooting

Earlier helpers could stop at `timeout: firmware IQ calibration completion`.
The Archer accepted the mailbox command without returning the expected
completion event. The updated Windows helper runs the RTL8821AU calibration
on the host for this adapter at 20 MHz. It checks for repeatable transmit
and receive measurements before starting discovery. The routine follows
[Linux rtw88](https://github.com/torvalds/linux/blob/master/drivers/net/wireless/realtek/rtw88/rtw8821a.c)
and uses the separate TX and RX mask registers from
[Realtek PHYDM](https://github.com/aircrack-ng/rtl8812au/blob/v5.6.4.2/hal/phydm/halrf/rtl8821a/halrf_iqk_8821a_ce.c).
If the initial measurements disagree, Preview 11 waits for the helper to
exit and tries a fresh calibration once within the same 25-second startup
deadline. The checks are unchanged. Other errors stop startup immediately.
If calibration still fails, record the error and stop. Keep the matching app
and helper together. A successful check alone cannot verify discovery.

## Restore normal Wi-Fi

Close Windfall, leave the Archer plugged in, run `ArcherSetup.exe` as
administrator again and enter `RESTORE`. Run `--check` and verify the
original `netrtwlanu.inf` driver. If the adapter reconnects to Wi-Fi, the
disconnected-link guard will stop a new switch. This is expected.

If restoration fails, use Device Manager to check the hardware ID
`USB\VID_2357&PID_011F`. On that device only, choose **Update driver →
Browse my computer → Let me pick** and select the compatible TP-Link
Wireless USB Adapter driver. If it is missing, stop. Leave the Intel
adapter and the Windows Driver Store intact.

## Source

The [patch](archer-radio.patch) adapts
[WinDrop at 45a2590](https://github.com/khy1414khy/WinDrop/tree/45a25904e599caec3cc8c39058e9fcad154f018f)
under GPL-2.0-only. Changes made on 14 December 2026 include the radio
helper, the interactive setup tool, driver checks, simulated endpoints
and the connection between the Rust and .NET processes. On 15 December
2026 the helper gained follow-up discovery queries and separate connection
error codes. When connection slots run out, it reclaims the oldest drained
TIME-WAIT socket after a chance to send the final acknowledgment. The
eight-socket limit is unchanged. On 18 December the helper gained a
bounded wait for replies, adaptive rates for large 2.4 GHz sends and
a local patch to smoltcp 0.12.0 for outbound data retries. Follow the
[build steps](technical-guide.md#run-the-simulation-first) for both
patches on a clean checkout. Both programs must use protocol 2.
