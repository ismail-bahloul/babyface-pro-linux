# Sending patches with git send-email

How to mail a kernel patch series from this repo with `git send-email`
(via Gmail SMTP). Written down so a future submission (v2, etc.) is a
paste, not a re-investigation.

> Status 2026-10-27: v7 was sent at 11:31 UTC as `[PATCH v7 0/8]`,
> nine messages, `Result: 250` on each, no RFC tag and no separate ping.
> It is in the linux-sound archive; the thread is the only one found by
> `s:"RME Babyface Pro driver"`.  This recipe stays for v8 or for
> replying on the list.
>
> Status 2026-11-05: v8 was sent as `[PATCH v8 0/8]`, answering Takashi's
> review of v7 (guard() locking, memcpy() in the PCM copies, a bounded
> `bf_seen_before()`, a second look at Sashiko).  It is numbered v8 on
> purpose, so the cover letter reads as the reply to his review.  The
> recipe below stays for v9 or for replying on the list.

## Prerequisites (CachyOS/Arch)

```sh
sudo pacman -S perl-io-socket-ssl perl-authen-sasl
```

Without these Perl modules `git send-email` can't do TLS with
certificate verification (`IO::Socket::SSL`) or SMTP auth (`Authen::SASL`),
and it bails out at the SMTP step.

From v9 on, mail goes out as `ismail@ismailbahloul.com`, the address in
the `Signed-off-by:` lines and the MAINTAINERS entry.

**Never through Brevo** (the domain's own outgoing relay): it adds an
HTML part to every message, and the vger lists reject any mail with one.
That is what happened to the snd-usb-audio fix of 2026-11-30: linux-sound
and stable bounced it ("HTML message rejected"), only the direct
recipients got it, with broken whitespace.

Send through Gmail's SMTP instead, with the domain address added as a
verified alias: Gmail settings, Accounts, "Send mail as", add
`ismail@ismailbahloul.com` (the verification mail arrives in the same
inbox, through Cloudflare Email Routing).  Gmail sends git send-email's
text/plain as it is.  The login is the Gmail account with an App
Password; the password stays in your password manager.

## Repo-local SMTP config

```
git config sendemail.smtpserver smtp.gmail.com
git config sendemail.smtpserverport 587
git config sendemail.smtpencryption tls
git config sendemail.smtpuser i.bahloul01@gmail.com
git config sendemail.from "Ismaïl Bahloul <ismail@ismailbahloul.com>"
git config sendemail.confirm auto
```

Before the real run, send to yourself only and check the message is a
single text/plain part with the tabs intact (`git am` it in a scratch
tree).

## Generate the series (threaded cover letter + 3 patches)

From the linux-next checkout where the driver is integrated
(`sound/usb/babyfacepro/` + Makefile/Kconfig/MAINTAINERS), on the
branch holding the series:

```sh
git format-patch --rfc --cover-letter -v4 -o /tmp/v4 origin/master..v4b
```

**Two traps that bit v4 while it was being cut:**

1. The linux-next clone's local git config used to say
   `Iswad <iswadlillah@gmail.com>`. The commits were fine (they were
   made with `-c user.name/-c user.email`), but `format-patch` stamps
   the **cover letter** with the config identity, so it came out under
   the old name while every patch said the right one. Check
   `git config user.email` in the clone, or pass `--from=`.
2. Do not put a line of dashes in a commit message. A
   `----------------` underline under a section heading looks like the
   `---` separator to `git am`, which truncates the message there.
   checkpatch catches it ("Invalid commit separator"), so always run
   checkpatch on the **generated patch files**, not only on the
   sources.

## Before sending: the blocker (resolved in v8)

v7 patch 1 carried `FILL-IN-BEFORE-SENDING` in place of David Fredman's
address, in both the `Co-developed-by:` and his `Signed-off-by:`. His
GitHub author address is a `users.noreply.github.com` one, which is
not valid for the DCO. The placeholder was deliberate: checkpatch
reported it as an ERROR and `git send-email` could not parse it as an
address, so the series could not go out by accident with his credit
missing or wrong.

That is resolved as of v8: patch 1 now carries
`David Fredman <davfre@gmail.com>` in both trailers.  There is no
placeholder left, so the old safety net is gone.  Re-read those two
trailers before sending.

## Send

The current series is v9 (`patches/v9-*.patch`), once it is final: run
on the card with `regress.sh` and reviewed.  The command below still
names v8's files; change it to v9's.  Run it once with
`--dry-run` first: it prints every mail with its recipients and sends
nothing.  The driver PR must be merged before the real run.

```sh
cd /home/iswad/DATA/05_Code/Projects/babyface-pro-linux

git send-email \
  --from='Ismaïl Bahloul <ismail@ismailbahloul.com>' \
  --to=linux-sound@vger.kernel.org \
  --cc=tiwai@suse.com \
  --cc=perex@perex.cz \
  --cc=linux-usb@vger.kernel.org \
  --cc=alsa-devel@alsa-project.org \
  --cc=linux-kernel@vger.kernel.org \
  --cc=corbet@lwn.net \
  --cc=skhan@linuxfoundation.org \
  --cc=rdunlap@infradead.org \
  --cc=linux-doc@vger.kernel.org \
  patches/v8-00*.patch
```

The last four Cc lines are the Documentation reviewers `get_maintainer.pl`
names for patch 8.  `git send-email` adds David Fredman by itself, from
his `Co-developed-by`/`Signed-off-by` trailers (patches 1, 2, 3, 5, 6).
`get_maintainer.pl` also lists "Mark Brown": that is the linux-next
"Add linux-next specific files" commit, not a contributor to this
driver, so he is left out.

At the `Password for 'smtp.gmail.com':` prompt, paste the App Password
(spaces are OK). At the `Send this email?` prompt, `a` confirms all
emails in the series. `Result: 250` after each email means accepted.

## Recipient notes

- Re-run `get_maintainer.pl` before mailing, MAINTAINERS entries change.
- It is clean as of 2026-09-13: Jaroslav Kysela, Takashi Iwai and the
  sound lists. It was **not** clean before that date: two comments
  mentioned the userspace app's Rust implementation, and
  `get_maintainer.pl` matches `\brust\b`, so it pulled the entire Rust
  for Linux review team and rust-for-linux@vger.kernel.org onto a USB
  audio patch. The word is gone from the sources; keep it that way.
- `alsa-devel` is moderated for non-subscribers, so that copy may be
  delayed; `linux-sound` and `linux-kernel` go out immediately.
