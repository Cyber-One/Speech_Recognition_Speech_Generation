# Documentation Markdown Checklist

Use this checklist before pushing documentation updates.

## Beginner Clarity

- Explain robotics/electronics terms in plain language first.
- Keep hardware steps ordered and testable.
- Include expected serial output where useful.
- Keep pin names consistent with firmware constants.

## Markdown Rendering (GitHub)

- Use one `#` title per file.
- Keep heading levels ordered (`##` then `###`).
- Use fenced code blocks with language labels (`bash`, `c`, `txt`).
- Keep list indentation consistent for nested bullets.
- Avoid raw tabs in markdown source.
- Avoid trailing spaces unless required.

## Hardware Docs Quality

- Use tables for pin maps.
- Keep addresses and registers in monospace.
- Put ASCII wiring diagrams in fenced `txt` blocks.
- Re-check diagram alignment in GitHub preview.

## R-2R DAC Notes

- State resistor values explicitly (`R = 10 kΩ`, `2R = 20 kΩ`).
- Mark `GPIO7` as MSB and `GPIO0` as LSB.
- Show analog chain: DAC output -> RC filter -> amplifier.
- Include safety note: do not drive speakers directly from GPIO pins.

## Quick Validation

1. Open markdown preview.
2. Verify headings, lists, and tables.
3. Verify code blocks render correctly.
4. Verify wiring diagrams remain aligned.
5. Confirm docs match current firmware behavior.
