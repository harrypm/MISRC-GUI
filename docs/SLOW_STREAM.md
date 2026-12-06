# Server → Client RF stream on a slow link (slow stream)

In **Server** / **Client** mode the Server sends the Client the full raw
capture: 4 bytes per sample pair, which is 160 MB/s at 40 MSPS and 80 MB/s at
20 MSPS. A 1 GbE link carries about 117 MB/s.

When the link is slower than the capture, the Server keeps what the Client has
not received yet and sends it as fast as the link allows. The Client gets
every byte, later. Nothing is dropped and the Client's recording is complete.
The same holds when the Client machine is the slow side and takes the data
slower than the capture produces it.

On a link that carries the capture rate (2.5 / 5 / 10 GbE, a dual link, or a
20 MSPS capture on 1 GbE) the stream runs in real time and nothing below
applies.

Related pages: [MONITOR_MODES.md](MONITOR_MODES.md) (network modes and the
low-bandwidth Monitor & Remote client).

## What you see

- **The Client runs behind the Server.** Its waveform, its Audio Mon and its
  recording show the capture as it arrives, not as it happens. The Network
  status line says how far behind it is.
- **Record on the Client records what the Client shows.** Start the recording
  at the start of the capture, while the Client is not behind yet.
- **Stop ends the capture on the Server at once.** The Client keeps receiving
  and recording until it has the last byte, then finishes the recording by
  itself. The status line shows how much is left. Stopping the recording by
  hand before that ends it where the Client is.
- **Audio stays in step with the RF.** The Server holds the audio back with
  the RF it belongs to, so the Client's WAV and RF files cover the same
  stretch of the capture (within half a millisecond in tests).

Network status lines:

| Where | Line | Meaning |
|---|---|---|
| Client | `Connected to <server>; RF slow stream: 1.3 GiB (8 s) behind` | The link is slower than the capture; the Client is this far behind |
| Client | `Server stopped; receiving the rest: 947 MiB left, about 9 s` | The capture has ended; the recording finishes when this reaches zero |
| Client | `Still receiving the previous capture: … left, about …; the start of the new one will be missing here` | A new capture was started before the Client had the rest of the previous one |
| Client | `RF SLOW STREAM AT RISK: server <reason>; … behind` | The Server's spool has a problem; the stream stops if it does not clear |
| Client | `SERVER RF SPOOL: <reason>; stream dropped, …` | The Server could not keep the backlog; this recording has lost data |
| Server | `Listening :8080; RF slow stream: client 1.0 GiB behind; spool 1.1 GiB on disk; drops 0` | A Client is behind; this much of the backlog is in spool files |
| Server | `RF slow stream at risk (<reason>): client … behind` | The spool has a problem |
| Server | `RF slow stream stopped (<reason>): dropped RF:… Audio:…` | The backlog could not be kept; the Client's stream was cut |

Reasons are `spool full`, `spool disk too slow` and `spool failed`.

## How far behind

At 40 MSPS on 1 GbE the backlog grows by about 43 MB/s while the capture runs
and shrinks by about 117 MB/s once it has stopped:

| Capture length | Backlog on the Server at Stop | Client has the last byte after Stop |
|---|---|---|
| 10 min | 26 GB (24 GiB) | about 4 min |
| 1 h | 155 GB (144 GiB) | about 22 min |
| 2 h | 310 GB (288 GiB) | about 44 min |

The status lines count in GiB.

## The spool folder

The Server holds the first 128 MiB of a Client's backlog in memory. Beyond
that it writes the backlog to temporary spool files and reads it back when the
link has room. The spool disk therefore writes at the capture rate and reads
at the link rate at the same time: use a fast local disk (SSD or NVMe), with
room for the backlog in the table above.

| System | Default folder |
|---|---|
| Linux, macOS | `$XDG_CACHE_HOME/MISRC/net-spool`, or `~/.cache/MISRC/net-spool` |
| Windows | `%LOCALAPPDATA%\MISRC\net-spool` |
| Android | none: an Android Server has no spool |

- The spool files have no names in the folder, so the folder looks empty while
  the disk fills. The system frees the space when the Client has caught up,
  when the Server closes, and also when the Server crashes.
- The Server keeps 5 GiB of the disk free. When the spool reaches that floor
  (or its size cap), or the disk cannot keep up, the Server shows the reason
  and cuts the Client's stream. The Client's recording is then flagged as
  incomplete, as with any lost stream.

Set these environment variables for the Server before starting it:

| Variable | Effect | Default |
|---|---|---|
| `MISRC_NET_SPOOL_DIR` | Folder for the spool files. Set it to an empty value to turn the slow stream off | the folder above |
| `MISRC_NET_SPOOL_MAX_GB` | Size cap of the spool, in GiB | no cap |
| `MISRC_NET_SPOOL_KEEP_FREE_GB` | Free space to leave on the spool disk, in GiB | 5 |
| `MISRC_NET_RF_LIMIT_MBIT` | Ceiling for one RF stream, in Mbit/s, for a link shared with other traffic | no ceiling |

## Limits

- **Start the next capture after the Client has received the rest.** A Client
  that is still receiving the previous capture joins the new one late: the
  start of the new capture never reaches it.
- **Keep the Server running until the Client has finished.** Closing the
  Server, or switching its network mode, discards the backlog.
- **A link that goes down is not a slow link.** A break of a few seconds is
  made up: the Client receives what it missed (tested with 5 s). When five
  status requests in a row get no answer, which took 6 to 9 s in tests, the
  Client counts the Server as lost and ends its recording as incomplete, as
  before.
- **A Client that takes no data for 30 s is disconnected.** The Server frees
  that Client's backlog, and the Client's recording is flagged as incomplete.
- **Both sides need this version.** An older Client keeps the earlier
  behaviour (cut at 256 MiB behind, recording flagged as having lost data), and
  so does any Client of an older Server or of a Server without a spool folder.
- The stream is the full raw data, not compressed. A capture at 40 MSPS over
  1 GbE always ends behind; see the table above.
