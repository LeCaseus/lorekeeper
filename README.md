# lorekeeper

`ghcr.io/lecaseus/lorekeeper`

![version](https://img.shields.io/github/v/release/LeCaseus/lorekeeper)
![last commit](https://img.shields.io/github/last-commit/LeCaseus/lorekeeper)
![C++](https://img.shields.io/badge/C%2B%2B-17-00599C?logo=cplusplus&logoColor=white)
![license](https://img.shields.io/github/license/LeCaseus/lorekeeper)

Lorekeeper is the backend for the personal website: [cheztervargas.com](https://cheztervargas.com). It is a C++ HTTP server that takes care of the bits and pieces that a static site can't: reactions, guestbook, direct comments on content pages, and incoming webmentions.

Submissions are automated and most of them go live straight away. However, anything that looks like spam (links in a message, a repeated message, a suspicious website) is held back until I've manually moderated it via a bash script that I didn't include here.

> If you are wondering why the name lorekeeper, well it was originally supposed to be a server that handles serving ALL my content dynamically before I switched to a Static Site Generator. It was supposed to keep all my lore, if you catch my drift.

---

### +++ Features included in the code +++

- **Reactions.** A heart on each post. Visitors get one per post, and the IP is hashed before it's stored.
- **Guestbook and comments.** Name and website are optional. The message is required. Five submissions per hour per visitor, counted across both.
- **Webmentions.** Other sites can notify me when they link here. The server fetches the page to check the link is real, pulls out the author and a short excerpt, and queues it for review. The fetch refuses private addresses and follows redirects by hand.
- **A moderation queue.** Everything pending waits behind admin routes, which are gated by a token and only reachable through my reverse proxy.

The databases are SQLite, one file per feature, and they live in a `data/` directory on my home server and outside this repo.

### +++ How to run this project +++

It is meant to run as a podman quadlet, so build it with the included `Containerfile`:

```sh
podman build -t lorekeeper .
```

Configuration is all environment variables. Set an `EnvironmentFile=/path/to/lorekeeper/.env` and insert the following:

- `LOREKEEPER_ADMIN_TOKEN`: required for any admin route, otherwise they all refuse.
- `LOREKEEPER_IP_HASH_SECRET`: keys the IP hashes. Change it and every stored hash stops matching its visitor, so set it once and keep it.
- `LOREKEEPER_SITE_BASE_URL`: defaults to my domain. Set this to yours.
- `LOREKEEPER_PORT` and `LOREKEEPER_BIND_ADDRESS`: default to `3050` and `0.0.0.0`.

Other variables are listed at the top of `main.cpp`.

### +++ A few things to know +++

- It trusts `X-Real-IP` from the proxy in front of it. Don't expose the port directly, or visitors can fake their address.
- The page prefixes (`blog/`, `notes/`, `photos/`) match how Hugo lays out my site. If yours differs, `is_valid_page` and the webmention target check will need changes.
- There are no tests. I check things by hand on the real site, which is a sensible setup for just a personal project.
- The moderation client is not in this repo. It runs from my own PC.

This is built for one site. You're welcome to read it, borrow from it, or run it yourself, and it's MIT licensed, so take what's useful.

### +++ License +++

MIT. See [LICENSE](LICENSE).
