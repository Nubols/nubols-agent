# Use Nubols from your phone

Open the Nubols on your computer from your phone, wherever you are. The two talk directly
over [Tailscale](https://tailscale.com), a private network between your own devices, so your
chats never pass through Nubols Cloud.

This needs Nubols Desktop newer than 0.4.0, and Tailscale on both devices.

## Set it up

1. **Install Tailscale on the computer.** [Download it](https://tailscale.com/download), open it
   and sign in. On Windows, install the Windows version, even though Nubols uses WSL.
2. **Install Tailscale on the phone**, from its app store. Sign in with the same account and
   turn it on.
3. **Turn it on in Nubols.** In the desktop app, open **Settings → Connections → Phone**
   and turn on **Use from your phone**. If something is missing, that page says what and links to where you change it.
   The first time, Tailscale asks you to allow HTTPS for your network.
4. **Connect the phone.** Choose **Show code**, scan it with the phone's camera and open the
   link. The code works once, for five minutes.
5. **Accept it.** Both screens show the same number. Accept the phone on the computer only if
   the numbers match.

You do not need to change any DNS records. Allowing HTTPS lists the names of your computer and
your Tailscale network in a public certificate log. The names give nobody access, but rename the
computer in Tailscale first if its name is private.

## Or use it from Nubols Cloud

With a Nubols Cloud account, your computer can appear beside your Cloud sessions on
`nubols.com/app`, on any of your devices. There is no code to scan:

1. In the desktop app, sign in to **Nubols Cloud** in **Settings → Connections**.
2. In **Phone**, in the same list, turn on **Use from your phone** and **Show in Nubols Cloud**.
3. On the other device, with Tailscale on, open `nubols.com/app` and choose **Connect** beside
   the computer's name.
4. Accept the device on the computer, in **Phone**, if both screens show the same number.

A green dot beside a name means it is online, a red one that it cannot be reached. Your account
keeps only the computer's name and Tailscale address. The chats still go directly between your devices,
and signing in to your account is not enough to connect: you accept each device on the computer.
Logging out of Nubols Cloud disconnects that browser from the computer.

## Every day

Open `my.nubols.com` on the phone, with Tailscale on. The computer must be on and awake.

Nubols keeps running in the background after you close the app, for as long as **Use from your
phone** is on. After the computer restarts, open Nubols once.

## Choose what a phone can do

Each phone has its own settings in **Settings → Connections → Phone**:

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
**Settings → Connections → Phone**.

## Disconnect a phone

- **One phone:** remove it in **Settings → Connections → Phone**, or choose **Disconnect this device** in the
  phone's own menu.
- **All of them:** turn off **Use from your phone**. They connect again when you turn it back on.
- **Unused phones:** a phone you do not use for 10 days is removed.

Access ends at once, also in pages that are already open. If you lose a phone, remove it in
Nubols and in Tailscale's list of devices.

## Where your data goes

- `my.nubols.com` and `nubols.com/app` only serve the page. Messages, files and the phone's key travel between the
  phone and the computer over your Tailscale network, encrypted.
- Each phone has its own key. It stays in that phone's browser; the computer keeps only a hash of
  it, in `~/.nubols/phone-access.json`. It works only from the Tailscale account that connected it.
- Nubols still listens only on the computer itself. Tailscale forwards port 7443 to it, inside
  your network and not on the public internet.

## If it does not connect

| What you see | What to do |
| --- | --- |
| Tailscale is not installed, not running or not connected | Open Tailscale on the computer and sign in |
| Tailscale gave this computer no name | Turn on **MagicDNS** on [Tailscale's DNS page](https://login.tailscale.com/admin/dns) |
| Allow HTTPS for your Tailscale network | Choose **Open the page** and allow it. Nubols continues by itself |
| The phone cannot reach the computer | Check that the computer is awake, and that Tailscale is on in both with the same account |
| `my.nubols.com` shows another page, or an old one | Reload the page |
| The code was used or is too old | Choose **Show code** again |
| Your computer no longer accepts this device | It was removed. Connect it again with a new code |

For the routes behind this page, see the [HTTP API](api.md#phones).
