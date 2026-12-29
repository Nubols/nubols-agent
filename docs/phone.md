# Use Nubols from your phone

Open the Nubols on your computer from your phone, wherever you are. The two talk directly
over [Tailscale](https://tailscale.com), a private network between your own devices, so your
chats never pass through Nubols Cloud.

This needs Nubols Desktop newer than 0.4.0, and Tailscale on both devices.

## Set it up

1. **Turn it on.** In the desktop app, open **Settings → Remote access** and turn it on. If
   Tailscale is missing or signed out, that page says so and links to what you need. On Windows,
   install the Windows version of [Tailscale](https://tailscale.com/download), even though Nubols
   uses WSL. The first time, Tailscale asks you to allow HTTPS for your network.
2. **Install Tailscale on the phone**, from its app store. Sign in with the same account and
   turn it on.
3. **Open `nubols.com/app` on the phone.** To keep it as an app, add it to the home screen first
   and open it from there: on an iPhone, the app and Safari do not share their connections.
4. **Scan the code.** Choose **Connect to an existing device**, then **Scan code**. On the
   computer, choose **Show code**. The code works once, for five minutes.
5. **Accept it.** Both screens show the same number. Accept the phone on the computer only if
   the numbers match, then choose what it can do.

You do not need a Nubols account or any DNS changes. Allowing HTTPS lists the names of your
computer and your Tailscale network in a public certificate log. The names give nobody access, but
rename the computer in Tailscale first if its name is private.

## Together with Nubols Cloud

One list shows your computers and your Cloud workspace, whichever you had first. **Add runtime**,
below the sessions, adds the other one.

- **Cloud on the desktop app:** log in during the welcome setup, or in **Settings → Runtimes**.
- **Your computer on any device logged in to Cloud:** while the desktop app is logged in and
  Remote access is on, your account lists the computer. Choose **Connect** beside its name, with
  Tailscale on, and accept the device on the computer. There is no code to scan.

A green dot beside a name means it is online, a red one that it cannot be reached. Your account
keeps only the computer's name and Tailscale address. Logging in is not enough to connect: you
accept each device at the computer. Logging out of Nubols Cloud disconnects the computers that came
from your account; those you scanned stay.

## Every day

Open `nubols.com/app` on the phone, with Tailscale on. The computer must be on and awake.

Nubols keeps running in the background after you close the app, for as long as Remote access is
on. After the computer restarts, open Nubols once.

## Choose what a phone can do

Each phone has its own settings in **Settings → Remote access**:

| Access | What it can do |
| --- | --- |
| View only | Reads sessions |
| Ask first (default) | Also sends messages. Commands, file changes, and reads outside the project or of hidden files wait for your approval on the computer, whatever the agent or session allows |
| Full access | Also approves, and runs anything as you do at the computer. Only for a phone you keep locked |

A phone sees every session by default. Choose **Chosen sessions** to pick them; it then cannot
start new ones.

No phone can read or change providers, keys, settings, connections or other phones, or open a
terminal.

## Name your devices

Name the computer in **Settings → General → Device name**, or in the welcome setup. Your other
devices show that name; without one they show its Tailscale name. Name each phone in
**Settings → Remote access**.

## Disconnect a phone

- **One phone:** remove it in **Settings → Remote access**, or choose **Disconnect** in the
  phone's own menu.
- **All of them:** turn off Remote access. They connect again when you turn it back on.
- **Unused phones:** a phone you do not use for 10 days is removed.

Access ends at once, also in pages that are already open. If you lose a phone, remove it in
Nubols and in Tailscale's list of devices.

## Where your data goes

- `nubols.com/app` only serves the page. Messages, files and the phone's key travel between the
  phone and the computer over your Tailscale network, encrypted.
- Each phone makes its own key, which stays in its browser and cannot be read or copied out, not even
  by the page. The computer keeps only the public half, in `~/.nubols/phone-access.json`. The key works only
  from the Tailscale account that connected it.
- The page runs only its own scripts, cannot be shown inside another site, and can only talk to
  Nubols and to Tailscale addresses.
- Nubols still listens only on the computer itself. Tailscale forwards port 7443 to it, inside
  your network and not on the public internet.

## If it does not connect

| What you see | What to do |
| --- | --- |
| Tailscale is not installed, not running or not connected | Open Tailscale on the computer and sign in |
| Tailscale gave this computer no name | Turn on **MagicDNS** on [Tailscale's DNS page](https://login.tailscale.com/admin/dns) |
| Allow HTTPS for your Tailscale network | Choose **Open the page** and allow it. Nubols continues by itself |
| The phone cannot reach the computer | Check that the computer is awake, and that Tailscale is on in both with the same account |
| The page says it is out of date | Reload it |
| The code was used or is too old | Choose **Show code** again |
| Your computer no longer accepts this device | It was removed. Connect it again with a new code |

For the routes behind this page, see the [HTTP API](api.md#phones).
