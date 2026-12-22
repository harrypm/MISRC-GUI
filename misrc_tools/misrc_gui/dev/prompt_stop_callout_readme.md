# Prompt log: stop callout (2026-12-22)

## Request (harrypm)

> I see to make a stop callout feature so that outher capture and control apps can key it to stop i.g
> vrecord QT6 so it can have a "stop with MISRC GUI level stop" for example

## Choices asked and answered (harrypm, 2026-12-22)

- Which stops send it: every recording stop, "but make it end selectable on the outher systems using the
  trigger signals" (the receiving app picks the reasons it follows).
- Direction: both ways, "needs a icon for this in timer/auto stop control".
- Reach: this machine only (127.0.0.1).
- Scope: both apps (MISRC GUI and vrecord-qt6) in this pass.

## UX change (HARD RULE 0)

First version: a row under Level autostop (chain-link ON/OFF toggle + "Follow external stop" label).
harrypm 2026-12-22 after a test with both apps running: "Move the button on MISRC GUI"; picked from
four mockups "Record Control: top row": an icon-only chain-link button at the right end of the top row
(after Arm / Disarm and the timer state), lit when ON; the status line and "Last: ..." line stay at the
bottom of the window.

- Sign-off: harrypm 2026-12-22, top-row placement: "good commit and push"
