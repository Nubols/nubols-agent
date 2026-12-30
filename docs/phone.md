# Use Nubols from your phone

Open the Nubols on your computer from your phone, wherever you are. The two talk directly
over [Tailscale](https://tailscale.com), a private network between your own devices, so your
chats never pass through Nubols Cloud.

This needs Nubols Desktop newer than 0.4.0, and Tailscale on both devices.

## Machines and remote controls

Everything here comes down to two things, each with its own page in Settings:

- A **machine** is where Nubols runs: your computer, or your Nubols Cloud workspace. Sessions and
  files stay on their machine.
- A **remote control** is a device you use a machine from: your phone, a browser, or the desktop app
  on another computer.

| Settings page | What it answers |
| --- | --- |
| **Machines** | Which machines do I see on this device? Add, open or remove one |
| **Remote controls** | Who can control this machine? Allow or remove a device |

The other pages under **Settings** (General, Providers, Sessions) and **Remote controls** belong to one
machine. With two or more machines, its name is beside the page's title: choose it there to see
another machine's settings. Your chat stays where it is.

The sidebar's pages work the same way when you have two or more machines:

| Page | What it shows |
|---|---|
| **Agents**, **Capabilities** | One machine's, starting with the one in use. Choose another beside the title |
| **Search** | The sessions of all your machines. Opening one takes you to its machine |
| **Dashboard → Usage** | The usage of all your machines added up, and each one's share. **Plans** shows one machine's, chosen beside its title |

**Search** and **Usage** can also show a single machine. They name any machine that is off, as its
sessions and usage are not included. A remote control can read a computer's agents and capabilities, and
change them when it has full access or the terminal.

On a phone, swipe right anywhere to open the sidebar and left to close it. The pages, settings, search
and a new session are at its bottom; **More** has **Add machine**. In a session, swipe left to open the
terminal, files and review, and right to close them. Settings opens over the page: swipe right to go
back to its list, and pull its title down to close it.

One device can be both. Your computer is a machine your phone controls, and its desktop app is a
remote control of Nubols Cloud.

## Set it up

1. **Turn it on.** In the desktop app, open **Settings → Remote controls** and turn it on. If
   Tailscale is missing or signed out, that page says so and links to what you need. On Windows,
   install the Windows version of [Tailscale](https://tailscale.com/download), even though Nubols
   uses WSL. The first time, Tailscale asks you to allow HTTPS for your network.
2. **Install Tailscale on the phone**, from its app store. Sign in with the same account and
   turn it on.
3. **Open `nubols.com/app` on the phone.** To keep it as an app, add it to the home screen: once
   you are in, the page says how. On an iPhone it is quicker to do that first, as the app and
   Safari do not share their connections.
4. **Scan the code.** Choose **My computer**, then **I have it, continue**. On the computer, choose
   **Show code** in **Settings → Remote controls**, then scan it with **Scan code**. The code works
   once, for five minutes. To connect from another computer, choose **Copy code** and paste it: it
   connects by itself.
5. **Accept it.** Both screens show the same number. Accept the phone on the computer only if
   the numbers match, then choose what it can do. **Settings** says **A device is waiting** beside
   **Remote controls**, also while the app is using another machine.

You do not need a Nubols account or any DNS changes. Allowing HTTPS lists the names of your
computer and your Tailscale network in a public certificate log. The names give nobody access, but
rename the computer in Tailscale first if its name is private.

## Together with Nubols Cloud

One list shows your computers and your Cloud workspace, whichever you had first. The **+** below the
sessions, or **Settings → Machines → Add machine**, adds the other one.

**You have Cloud and want to add your computer:**

1. On the computer, install Nubols, then log into Nubols Cloud in **Settings → Machines**.
2. Turn on **Settings → Remote controls** there.
3. On each device you want to use it from, install Tailscale with the same account. The computer
   appears by itself, in the sidebar and under **Add machine**. Choose **Connect**, and accept the
   device on the computer. There is no code to scan. For a computer that is not in your account,
   choose **Use a code instead**.

**You have the desktop app and want to add Cloud:** log in during the welcome setup, or in
**Settings → Machines → Nubols Cloud**.

A green dot beside a name means it is online, a grey one that Nubols is still connecting, and a red
one that it cannot be reached. A computer that is switched off turns red after about 10 seconds.

Your account
keeps only the computer's name and Tailscale address. Logging in is not enough to connect: you
accept each device at the computer. Logging out of Nubols Cloud disconnects the computers that came
from your account; those you scanned stay.

## Every day

Open `nubols.com/app` on the phone, with Tailscale on. The computer must be on and awake.

Nubols keeps running in the background after you close the app, for as long as Remote controls is
on. After the computer restarts, open Nubols once.

The computer's own **Dashboard** is in the sidebar while you use it, with the usage of its sessions.
A phone limited to chosen sessions cannot see that usage.

## Choose what a phone can do

Each phone has its own settings in **Settings → Remote controls**:

| Access | What it can do |
| --- | --- |
| View only | Reads sessions |
| Ask first (default) | Also sends messages. Commands, file changes, and reads outside the project or of hidden files wait for your approval on the computer, whatever the agent or session allows |
| Full access | Also approves, runs anything, and changes agents, capabilities, providers and settings, as you do at the computer. Only for a phone you keep locked |

A phone sees every session by default. Choose **Chosen sessions** to pick them; it then cannot
start new ones.

**Terminal** is off by default. Set it to **Allowed** to open a terminal on the computer from that
phone, in the panel on the right of a session, and to change its settings. Nothing asks first there, and its access and chosen
sessions do not limit it. A shell ends when the phone closes the page or loses the connection, and
when you turn this off; a program it left running in the background may go on.

A red **!** marks each device with full access or the terminal: anyone in your Tailscale network who
gets into your account on it could run any command on the computer. Allow them only on a device you
keep locked.

On the phone, **Settings → Remote controls** shows only its own access to that computer. The other devices are listed
and changed at the computer, so a lost phone cannot let anyone in.

Only a phone with full access or the terminal can change providers, keys and settings. No phone can change
connections or other phones in the app. One
that can run any command could reach them that way.

## Name your machines

Name the computer in **Settings → General → Machine name**, or in the welcome setup. Your other
devices show that name; without one they show its Tailscale name. **Machine icon**, below it, picks
the icon and color shown beside the name. The icon you pick for Nubols Cloud stays on the device
where you pick it.

The bottom of the sidebar names what the app itself is, whichever machine you are using: your
computer's name in its desktop app, **Nubols Cloud** on the website, and **iPhone (Remote control)** on
a phone. Name each phone in
**Settings → Remote controls**.

## Remove a phone or a machine

You can remove either one from the other. Nothing on the computer is deleted.

- **On the computer:** remove the phone in **Settings → Remote controls**.
- **On the phone:** remove the computer in **Settings → Machines**. If your Cloud account lists the
  computer, it leaves the account on every device, and the desktop app there is logged out of Cloud.
- **All phones:** turn off Remote controls. They connect again when you turn it back on.
- **Cloud on the desktop app:** choose **Log out** in **Settings → Machines → Nubols Cloud**. The
  computer leaves your account too. If the app could not reach Cloud, remove the computer in Cloud.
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
