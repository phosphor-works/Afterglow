# afterglow-ssh

> Connect with OpenSSH and keep Afterglow's remote commands working in the session.
> Every argument after `ssh` goes to ssh verbatim; Afterglow sets up the shared connection and socket forwarding itself.

- Connect to a host:

`afterglow ssh {{host}}`

- Connect through a non-default port:

`afterglow ssh -p {{2222}} {{host}}`

- Connect with a specific identity file:

`afterglow ssh -i {{identity}} {{host}}`

- Run a command on the host and keep the remote socket available:

`afterglow ssh {{host}} {{command}} {{argument}}`

<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
