<h1>
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/header-dark.svg">
    <img src="docs/header.svg" alt="Basil Bulk" height="64">
  </picture>
</h1>

### *A touch panel for the things you buy by the case and use one at a time.*

Part of [Basil](https://github.com/sabourinj/Basil): [Android](https://github.com/sabourinj/basil-android) · [Web](https://github.com/sabourinj/basil-web) · [Server](https://github.com/sabourinj/basil-server) · [Capture](https://github.com/sabourinj/basil-capture) · **Bulk**

**Anyone in the house keeps the count right, with nothing to learn**: no app, no
sign-in, no menus. The only rule is *grab one, tap Take*. The **−** on its row
does it in one tap.

A touch panel for the household things that come in a case and get used one at
a time. You buy 48 AA batteries at Costco, you scan the case once, and from
then on **this screen is where "how many are left?" is answered and
corrected** — on a **reTerminal D1001** (ESP32-P4, 800x1280, 8")
running [ESPHome](https://esphome.io/), talking straight to
[Basil Server](https://github.com/sabourinj/basil-server), or to a
[Grocy](https://grocy.info/) server.

It is a companion to [Basil Capture](https://github.com/sabourinj/basil-capture),
which is the other half of the same problem: Capture is for things with a
barcode, scanned as they are consumed. Bulk is for everything whose barcode
was on the *box* — the batteries, the dishwasher tabs, the dog poop bags, the
paper towels. Nobody prints a barcode on battery number 31.

```
[reTerminal D1001]  ---- HTTPS/HTTP ---->  [Basil Server or Grocy]
   ESP32-P4, 8"                              REST API
   reads the list, draws it,
   consumes and corrects stock
```

**No Pi, no MQTT, no broker, no Home Assistant in the path.** The panel is the
client. If the server is up, this works; if it isn't, this says so. That is
the whole architecture — which also means there is exactly one copy of every
number, in Grocy, and a count corrected on the panel is instantly the count in
the Grocy web UI, in Basil Capture, and in the Basil phone app.

## How it knows what to show

Paired with Basil Server, a product appears on the panel when its **Bulk** box
is ticked: a column of Basil Server's own (`products.bulk`), so there is nothing
to set up. Importing from Grocy fills it from the old `bulk` userfield.

Against a Grocy server, it is the **`bulk` checkbox userfield**, ticked in
Grocy. That is the entire flag:

```bash
python3 tools/setup_userfield.py      # creates the field, once
```

Then tick it per product: *Grocy → Manage master data → Products → the
product*. Tap **Resync products** on the panel's settings page and it shows up.

## Where the "48" comes from

Nowhere in this repo. **Grocy already knows a case holds 48**, by one of the
two mechanisms it has for exactly this:

- the case's barcode carries an amount of 48 (*Products → Barcodes → Amount*), or
- the product has a purchase→stock quantity unit conversion, 1 case = 48 pieces.

Either way, Grocy's stock for that product is already counted in single
batteries, and a scan of the case in Basil Capture adds 48 of them. Basil Bulk
only ever reads that number and subtracts from it. **Nothing about a pack size
is stored on this device**, which is why there is never a second number to
reconcile.

If you set a product up as "1 case in stock" instead, this panel will faithfully
show you `1` and let you take one case off the shelf. That is a Grocy setup
problem, and `tools/bulk_preview.py` will show it to you before you go and
stand in front of the screen.

## The screens

**Starting up.** A title, a spinner and one line saying which part of the
wait this is — wifi first, then Grocy. Association alone takes about ten
seconds on this board, and without this screen every one of those seconds was
spent looking at the list with *Can't reach Grocy* under it: true, and
useless. It gives way the moment Grocy answers either way, or after
`startup_grace` (90 s) if it never does, because a panel stuck on **Starting
Up** tells you less than a list with an error under it.

**The list.** Scrolls by touch, biggest thing on the row being the count.
A `−` button on each row takes one off the shelf — the common case, one tap,
no navigation. An amber dot appears when a count is at or under the product's
Grocy minimum. Refresh and settings sit in the banner's top right, where
every other Basil panel keeps them.

All `max_items` rows exist as real widgets and LVGL scrolls the window over
them — seven and a bit are visible, and that bit of an eighth is the whole
affordance. It was a pager until it wasn't: declaring every row costs a fixed
amount of RAM, and the ceiling was already `max_items`, so there was nothing
to be gained by repainting one screenful. Dragging a row scrolls rather than
taps it, because LVGL hands the gesture up the scroll chain once it passes
the threshold.

**The status line** has the bottom of the screen to itself, and it is the
one place the panel explains itself: what a sync is doing and how far it has got, what Grocy
refused, what has not been tagged yet, and otherwise how old the counts above
it are — two lines when it needs them. No spinner: a sync that is reporting
its own progress in words does not also need something turning next to it.

**An item.** Tap anywhere else on a row. The name and count blown up, and six
things you can do, two to a line:

| Button | What it does in Grocy |
|--------|-----------------------|
| Take 1 / 2 / 3 / 4 | `POST /stock/products/{id}/consume`, that amount |
| Set count | `POST /stock/products/{id}/inventory` — an inventory correction |
| 🛒 | `POST /stock/shoppinglist/add-product` |

Every one of them answers. A dark chip appears the moment you tap, saying what
is being asked of Grocy, and Grocy's answer replaces it in green or red —
**Took 2 AA battery**, or Grocy's own words for why it refused. The chip is
drawn on LVGL's top layer rather than on a page, so it is visible from
wherever the tap was made, and it sits at the bottom edge, where the hand
that tapped is already looking.

**Set count** is the one that matters for bulk. Consuming is "one came off the
shelf"; setting the count is "I just counted, there are 31", and Grocy records
it as the inventory correction it is rather than as a consume that never
happened. The keypad is the whole lower screen.

**Settings.** How often to re-read the counts, the backlight timeout, and
**Resync products** for when you have just ticked the userfield on something.
When the backlight times out, the first touch only wakes the screen: it never
reaches the button under your finger, so a thumb on a dark panel can't take
one off a count. The next tap works as usual.

**The banner** is the brand on the left, set as the Basil app, Basil Web and
Basil Capture's display set it: the *Basil* wordmark in bold Roboto with the
leaf after it, on the same plum palette (`#5D3A50` body, `#422939` banner).
On the right, four signal bars
and a battery, read from the panel's own hardware: the charge-detect pin, and
GPIO18 through the board's 2:1 divider mapped to a percentage by Seeed's
discharge curve. The battery fills amber under 20%, red under 10%, and green
on the charger; an empty outline means no reading yet, which is a different
thing from a flat battery and looks like one. Both are drawn rectangles
rather than glyphs, so no icon font has to carry them at a size that matches
anything else. The home screen does not name itself — *Basil* is already
there, and *Bulk* under it was a label on the thing you were looking at; the
other pages do say which they are.

## Repo layout

```
hmi/                        the firmware - one config, one board (so far)
  basil-bulk.yaml           everything it does: the Grocy client, every screen
  basil_bulk.h              the parsing and formatting the lambdas lean on
  basil_pairing.h           pairing with Basil Server: the answers it reads
  basil_web.h               the phone pairing page and its sign-in
  basil_web_logo.h          that page's leaf, a small PNG kept in flash
  hardware-reterminal.yaml  reTerminal D1001: its board and its sizes
  basil-bulk-reterminal.yaml  dashboard stub (picks reterminal)
  secrets.example.yaml      wifi + API encryption key template
  basil_logo.png            the sprig in every banner
tools/                      laptop-side helpers; the panel needs none of them
  setup_userfield.py        creates the `bulk` userfield in Grocy
  bulk_preview.py           prints what the panel would show, and why
  basil_bulk_rules.py       the panel's rules, in Python, so they can be tested
  grocy.py                  a very small Grocy client for the two above
  tests/                    30 tests over the rules and the paged scan
```

The split between `basil-bulk.yaml` and `hardware-reterminal.yaml` is the same
one Basil Capture uses: the first owns every **decision**, the second owns
every **fact about the board** and every number the layout is drawn at. Adding
a second panel means writing a second hardware profile and nothing else — with
one caveat, `list_rows`, below.

## Flashing it

```bash
cd hmi
cp secrets.example.yaml secrets.yaml      # wifi and the API encryption key
esphome -s device reterminal run basil-bulk.yaml
```

First flash over USB-C; afterwards OTA. From the ESPHome dashboard, which
cannot pass `-s`, open `basil-bulk-reterminal.yaml` instead.

Needs ESPHome **2026.10+** — ESP32-P4, `esp32_hosted`, the `mipi_dsi`
`SEEED-RETERMINAL-D1001` preset and the `gsl3670` touch driver. Two values in
the hardware profile are marked `UNVERIFIED` (they come from community configs,
not from the vendor): `engineering_sample`, and the two LCD power-enable pins
on the IO expander. If the build fails or the screen stays dark, those are the
suspects, and they are commented as such.

**Colors.** ESPHome's preset for this panel says RGB, but on the glass Basil's
plum came out blue-violet with the green leaf still green: red and blue
swapped. The hardware profile's `panel_color_order` sets BGR, and that is
confirmed on the panel (plum body, green leaf). If a different unit shows the
opposite, set it back to `RGB` in your stub's substitutions.

## Pairing it with Basil Server

Nothing about the server is compiled in. A new panel boots to **Pair with Basil
Server**:

1. On Basil Server's admin page, open **Devices** and tap **Add a device**. It
   shows a code, good for ten minutes, and the server's address.
2. On the panel, tap a field and type the address and the code on the
   keyboard, then tap **Pair** (or the keyboard's OK key). Or pair from a
   phone instead (below).

The panel has no camera and no scanner, so the QR code on that page is for
Basil Capture; Bulk takes the same code typed. Set `basil_server_hint` in your
stub to the server's address and the field starts filled in, so you only type
the code.

**From a phone.** While the keyboard is down, the pairing screen shows a QR
code of the panel's own web page, on port 8088 as Capture's web admin:
`http://<its IP>:8088/`. It signs in
the way Basil Capture's web admin does:

* **Unpaired**, the QR code carries a setup token the panel makes for itself,
  and scanning it signs the phone straight in. Enter the server's address and
  code, and tap **Pair**. The fields fill in on the panel too, and the page
  says how pairing went. The token works only while the panel is unpaired:
  pairing forgets it, and **Settings → Unpair** makes a new one.
* **Paired**, `http://<its IP>:8088/` asks for a Basil Server username and
  password. The panel checks them with the server it is paired with, lets in
  only that server's admins, and signs in for 12 hours. That is how to pair it
  again, with another server or after removing it, from a phone. A server the
  panel can't reach lets nobody in: unpair on the panel, and the QR code works
  again.

**Signed in, the page shows the screen**, as Capture's shows its display: the
server, whether the screen is awake, which page is up, the item count, the
last sync and its result, beside a copy of the glass redrawn from what each
label on it says (the list with its counts, low dots, status line and toast,
an open item, the keypad, Settings or pairing, dimmed while it sleeps). The
Status card opens with Basil Server's health line: a green *Healthy*, an
amber *Running, with a warning* (still starting up, or the counts or the
product list not read for well past their interval), or a red *Needs
attention* (not paired, the key refused, or the last sync failed), with the
reasons under it. The page asks `/state` for it every two seconds, and the panel only builds that
while someone is looking. It is read-only: taps on the copy do nothing.

**Unpair and re-pair from the page**, as on Capture's: the Basil Server card
(folded once paired) has **Pair with another server** and **Unpair**, which
asks first and does what **Settings → Unpair** does on the panel: it forgets
the server and its key and goes back to the pairing screen. Everyone signed in
against that server is signed out, except whoever unpaired, who stays in to
pair it with the next one. Every card but Status folds, and the browser
remembers which ones you opened.

The page wears Basil Capture's web admin's template: the same header (Basil,
the leaf, *Bulk*), cards, sign-in card and credit line. There is no password
of the panel's own to set or keep. The page is not
ESPHome's `web_server` (which has only a fixed one) but a small page of the
panel's own, `hmi/basil_web.h`, on a server of its own. Port 80 stays
`captive_portal`'s, for the setup access point the panel opens when it can't
join its Wi-Fi: that is where a phone joined to it looks. `web_port` in
`basil-bulk.yaml` sets the page's port.

The server answers with the panel's **own API key**, kept in the panel's flash
and never published over the ESPHome API, and with its settings: which
shopping list the cart button adds to, set on the panel's row in the Devices
card, and reaching the panel within a minute. Which products count as bulk is
each product's own Bulk box on the server, not a panel setting. (A Basil Server
from before that column still sends a `bulk_field` setting naming a product
custom field, and the panel reads that field instead. After a reboot the panel
always asks its server again, so it follows a server update on its own.) Removing the panel there
revokes its key, and the panel goes back to the pairing screen.
**Settings → Unpair** forgets the key on the panel itself (the address stays,
so pairing again is only the code); remove it on the server too.

Needs Basil Server 0.3.1 or later. An older one would pair the panel as a
Capture, and the panel refuses that and says so.

### With a Grocy server instead

Grocy can't pair anything. Set its address and a key in your stub, and the
panel skips pairing and runs from those, as it always has:

```yaml
substitutions:
  device: reterminal
  grocy_url: !secret grocy_url            # http://10.0.0.5:9283/api
  grocy_api_key: !secret grocy_api_key
```

Get the key from *Grocy → Settings → Manage API keys*. It can consume and
correct stock, so treat it like a key to the pantry, and make one per device:
revoking the panel's shouldn't take anything else down with it.
`grocy_bulk_field` and `grocy_list_id` set the other two settings.

### From ESPHome Builder, pulling this repo

The whole config as the Builder needs it:

```yaml
substitutions:
  device: reterminal

packages:
  bulk:
    url: https://github.com/sabourinj/basil-bulk
    ref: main
    files: [hmi/basil-bulk.yaml]
    refresh: 0s
```

Only `basil-bulk.yaml` is listed because ESPHome clones the **whole repo** —
`hardware-reterminal.yaml`, `basil_bulk.h` and `basil_logo.png` all resolve
from that clone. `refresh: 0s` re-fetches every build, so a push to `main` is
picked up by the next one.

**`!secret` resolves against the Builder's own `secrets.yaml`, not this
repo's.** It needs three keys: `wifi_ssid`, `wifi_password` and
`basil_bulk_encryption_key` (plus `grocy_url` and `grocy_api_key` if you point
it at Grocy, above).

That last one encrypts the ESPHome API — the channel `esphome logs` and Home
Assistant use, not the server connection. Generate it with `openssl rand
-base64 32` and add it **before** the next build: the config references it,
so a missing `!secret` is a build failure rather than a warning.

**The first upload after a rename** is the one awkward step. The device still
answers to whatever it was called before, and this config names it
`basil-bulk-reterminal`, so the Builder would look for a hostname that does not
exist yet. Point it at the address the device has *now*, for that upload only:

```yaml
wifi:
  use_address: 192.168.1.50      # the device's current IP
```

It merges over the package's own `wifi:` block. Take it out once the panel has
booted under its new name — left in, OTA keeps chasing an address DHCP is free
to move.

## Checking the setup before you flash

```bash
python3 tools/bulk_preview.py
```

It walks Grocy exactly the way the panel does — the same paged scan, the same
userfield test, the same per-product stock lookup — and prints the list it ends
up with, plus the largest response it had to read. It only ever reads; nothing
in `tools/` consumes or corrects stock. Against Basil Server, add `--column`
to read each product's Bulk box rather than a userfield, as a paired panel does.

```
Grocy: http://grocy.local/api
Flag:  userfield bulk

ITEM                 LEFT  UNIT
-----------------------------------
AA battery             31  Pieces  <- low
Dishwasher tabs        44  Pieces
Paper towels            6  Rolls

3 item(s), 3 of 32 rows used.

Largest response read: 18,402 bytes (the panel's product_buffer is 65,536).
```

## How it reads Grocy, and why it is in two phases

Grocy has no "list me the products with this userfield ticked" endpoint.
Userfields are attached to each row *after* any query filter runs — this is
visible in Grocy's own `GenericEntityApiController::GetObjects` — so the
filtering has to happen on this end. That gives two phases:

1. **Product sync** (boot, Resync, every 6 h): page through `/objects/products`
   20 at a time, keeping the ticked ones. Paged rather than fetched whole
   because the full product list of a well-used Grocy is a few hundred KB, and
   ESPHome buffers and parses each response in one piece with no streaming
   option.
2. **Amount refresh** (after the sync, on the refresh timer, after every
   action): `GET /stock/products/{id}` per kept item. Small, bounded, and the
   one that runs after an action asks only about the product that changed.

Paired with Basil Server 0.8.29 or newer, neither: `GET /api/basil/bulk` gives
the products marked Bulk with their counts in one answer of a few KB, so the
sync, every refresh and every tap read that instead, and a product you mark
Bulk shows up on the next refresh, no Resync needed. An older server answers
404 and the panel reads it in the two phases above.

Both are chains: each request's `on_response` starts the next step, rather than
the actions that follow it. That holds whether or not ESPHome's HTTP action
blocks its automation until the response lands, and the scripts that issue one
request per item are `mode: queued` so a run started from the previous run's
response waits instead of being dropped.

## The limits worth knowing

| Thing | Value | Why it is a wall |
|-------|-------|------------------|
| `max_items` | 32 | The item arrays are fixed-size globals. Past this the panel drops the extras and **says so on screen** rather than quietly showing a short list. |
| `list_rows` | 32 | LVGL widgets in ESPHome are declared in YAML; there is no runtime creation, so every row the list can ever show is written out before the build. It must equal `max_items`: row N is item N. Changing it means regenerating the row blocks. |
| `page_size` / `product_buffer` | 20 / 64 kB | A product page bigger than the buffer arrives truncated and will not parse. The panel detects exactly this and says *"Product list too big — lower page_size"*; `bulk_preview.py` tells you the real number first. |
| Landscape | — | The size profile is laid out for portrait. Rotating to 90/270 leaves room for about three rows in the window, so `list_h` has to come down with it. |

## Tests

The rules the panel applies — which products count, how an amount prints, which
unit goes beside it — exist twice: in `hmi/basil_bulk.h` for the device, and in
`tools/basil_bulk_rules.py` so they can be run and argued with on a laptop.
The paged scan is tested end to end against a Grocy-shaped stub server.

```bash
cd tools && uv run --no-project python -m unittest discover -s tests
```

Keep the two copies in step. The tests only watch the Python one.

## What it deliberately does not do

- **No MQTT, no Home Assistant entities.** Adding them would mean a broker back
  in the path of a device whose whole point is not needing one. Grocy is the
  source of truth; anything that wants these numbers can ask Grocy. There *is*
  an `api:` block, but only so `esphome logs` has something to connect to —
  with no broker there is otherwise no way to read this device's log without a
  cable. Nothing is published through it; HA can adopt the panel and will find
  little more than its backlight.
- **No undo.** Basil Capture has one because a barcode scan is a reflex you can
  regret in half a second. Here, every destructive action is a deliberate tap
  on a named item, and **Set count** fixes any of them in five seconds.
- **No adding stock.** Buying is Basil Capture's job, or the Grocy UI's. The
  one correction this panel makes is the recount.
- **No barcode scanner.** If it has a barcode, scan it into Basil Capture.

## License

MIT. See [LICENSE](LICENSE).
