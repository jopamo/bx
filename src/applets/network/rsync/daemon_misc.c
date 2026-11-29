/*
 * Copyright (c) 2024, Klara, Inc.
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */
#include "config.h"
#include "lib/fd_ops.h"

#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "daemon.h"

static int daemon_rangelock(struct sess *, const char *, const char *, int);

#define	RSYNCD_LOG_FILE_PREFIX	"%t [%p]"

/* Compatible with smb rsync, just in case. */
#define	CONNLOCK_START(conn)	((conn) * 4)
#define	CONNLOCK_SIZE(conn)	(4)

int
daemon_apply_chmod(struct sess *sess, const char *module,
    struct opts *opts)
{
	struct daemon_role *role;
	const char *chmod, *which;
	int rc;

	role = (void *)sess->role;
	if (opts->sender)
		which = "outgoing chmod";
	else
		which = "incoming chmod";

	if (!cfg_has_param(role->dcfg, module, which))
		return 1;

	rc = cfg_param_str(role->dcfg, module, which, &chmod);
	assert(rc == 0);

	rc = chmod_parse(chmod, sess);
	if (rc != 0) {
		daemon_client_error(sess, "%s: failed to parse '%s': %s",
		    module, which, strerror(rc));
		return 0;
	}

	opts->chmod = chmod;

	return 1;
}

int
daemon_apply_chrootopts(struct sess *sess, const char *module,
    struct opts *opts, int use_chroot)
{
	struct daemon_role *role;
	int bnids;

	role = (void *)sess->role;

	/* If the client requested --numeric-ids, we'll just leave it be. */
	if (opts->numeric_ids != NIDS_OFF)
		return 1;

	/*
	 * If the parameter's not been specified, then its default depends on
	 * whether we're chrooted or not.  Note that `use_chroot` may be 0, 1,
	 * or 2, but the distinction between 1 and 2 (must chroot, try chroot)
	 * does not mattter because the caller shouldn't pass a try chroot if
	 * the chroot failed.
	 */
	if (!cfg_has_param(role->dcfg, module, "numeric ids")) {
		/*
		 * The client isn't aware that we're running with --numeric-ids,
		 * so we had to make this a tri-state to support a mode where we
		 * still send an empty list.
		 */
		if (use_chroot)
			opts->numeric_ids = NIDS_STEALTH;
		else
			opts->numeric_ids = NIDS_OFF;
		return 1;
	}

	/*
	 * Otherwise, we'll defer to a config-set value of numeric ids to
	 * determine if we're doing it or not.
	 */
	if (cfg_param_bool(role->dcfg, module, "numeric ids", &bnids) != 0) {
		ERR("%s: 'numeric ids' invalid", module);
		return 0;
	}

	if (bnids)
		opts->numeric_ids = NIDS_STEALTH;

	return 1;
}

int
daemon_apply_ignoreopts(struct sess *sess, const char *module, struct opts *opts)
{
	struct daemon_role *role;

	role = (void *)sess->role;
	if (!opts->ignore_errors &&
	    cfg_param_bool(role->dcfg, module, "ignore errors",
	    &opts->ignore_errors) != 0) {
		daemon_client_error(sess, "%s: 'ignore errors' invalid");
		return 0;
	}

	if (cfg_param_bool(role->dcfg, module, "ignore nonreadable",
	    &opts->ignore_nonreadable) != 0) {
		daemon_client_error(sess, "%s: 'ignore nonreadable' invalid");
		return 0;
	}

	return 1;
}

static const char *
daemon_fetch_outfmt(const struct sess *sess, void *cookie, char field)
{
	struct daemon_role *role;

	role = cookie;
	switch (field) {
	case 'a':
		return role->client_addr;
	case 'h':
		return role->client_host;
	case 'm':
		return role->module;
	case 'P':
		return role->module_path;
	case 'u':
		return role->auth_user;
	default:
		break;
	}

	return NULL;
}

int
daemon_apply_xferlog(struct sess *sess, const char *module, struct opts *opts)
{
	struct daemon_role *role;
	int logging;

	role = (void *)sess->role;
	if (cfg_param_bool(role->dcfg, module, "transfer logging",
	    &logging) != 0) {
		daemon_client_error(sess, "%s: 'transfer logging' invalid",
		    module);
		return 0;
	}

	if (!logging) {
		free(opts->logformat);
		opts->logformat = NULL;
	} else if (opts->logformat == NULL) {
		const char *cfgformat;
		int rc;

		rc = cfg_param_str(role->dcfg, module, "log format", &cfgformat);
		assert(rc == 0);

		opts->logformat = strdup(cfgformat);
		if (opts->logformat == NULL) {
			daemon_client_error(sess, "%s: out of memory", module);
			return 0;
		}
	}

	if (role->using_logfile && opts->logformat != NULL) {
		char *newformat;

		if (asprintf(&newformat, "%s %s", RSYNCD_LOG_FILE_PREFIX,
		    opts->logformat) == -1) {
			daemon_client_error(sess, "%s: out of memory", module);
			return 0;
		}

		free((void *)opts->logformat);
		opts->logformat = newformat;
	}

	if (opts->logformat != NULL) {
		log_format_init(sess);

		sess->role->role_fetch_outfmt = daemon_fetch_outfmt;
		sess->role->role_fetch_outfmt_cookie = sess->role;
	}
	return 1;
}

static int
daemon_chuser_resolve_name(const char *name, bool is_gid, id_t *oid)
{
	struct passwd *pwd;
	struct group *grp;
	const char *error;

	if (is_gid && (grp = getgrnam(name)) != NULL) {
		*oid = grp->gr_gid;
		return 1;
	}
	if (!is_gid && (pwd = getpwnam(name)) != NULL) {
		*oid = pwd->pw_uid;
		return 1;
	}

	long long rid = strtonum(name, 0, INT_MAX, &error);
	if (error != NULL)
		return 0;
	id_t id = (id_t)rid;
	if ((long long)id != rid ||
	    (is_gid ? (gid_t)id == (gid_t)-1 || (long long)(gid_t)id != rid
		    : (uid_t)id == (uid_t)-1 || (long long)(uid_t)id != rid))
		return 0;

	*oid = id;
	return 1;
}

int
daemon_chuser_setup(struct sess *sess, const char *module)
{
	struct daemon_role *role;
	const char *gidstr, *uidstr;
	int rc;

	role = (void *)sess->role;
	role->do_setid = geteuid() == 0;

	/* If we aren't root, nothing to do. */
	if (!role->do_setid)
		return 1;

	rc = cfg_param_str(role->dcfg, module, "uid", &uidstr);
	assert(rc == 0);
	if (!daemon_chuser_resolve_name(uidstr, false, &role->uid)) {
		daemon_client_error(sess, "%s: uid '%s' invalid",
		    module, uidstr);
		return 0;
	}

	if (cfg_has_param(role->dcfg, module, "gid")) {
		/* Group specified - it must resolve. */
		rc = cfg_param_str(role->dcfg, module, "gid", &gidstr);
		assert(rc == 0);
		if (!daemon_chuser_resolve_name(gidstr, true, &role->gid)) {
			daemon_client_error(sess, "%s: gid '%s' invalid",
			    module, gidstr);
			return 0;
		}

		return 1;
	}

	/*
	 * No group specified; try "nobody", then "nogroup", before erroring
	 * out.
	 */
	if (daemon_chuser_resolve_name("nobody", true, &role->gid))
		return 1;
	else if (daemon_chuser_resolve_name("nogroup", true, &role->gid))
		return 1;

	daemon_client_error(sess, "%s: no gid specified, cannot find one to use",
	    module);

	return 0;
}

int
daemon_chuser(struct sess *sess, const char *module)
{
	struct daemon_role *role;

	role = (void *)sess->role;

	if (!role->do_setid)
		return 1;
	if (role->gid != 0 && setgid((gid_t)role->gid) == -1) {
		daemon_client_error(sess, "%s: setgid to '%d' failed",
		    module, role->gid);
		return 0;
	}
	if (role->uid != 0 && setuid((uid_t)role->uid) == -1) {
		daemon_client_error(sess, "%s: setuid to '%d' failed",
		    module, role->uid);
		return 0;
	}

	return 1;
}

void
daemon_client_error(struct sess *sess, const char *fmt, ...)
{
	struct daemon_role *role;
	char *msg;
	va_list ap;
	int msgsz;

	role = (void *)sess->role;

	va_start(ap, fmt);
	if ((msgsz = vasprintf(&msg, fmt, ap)) != -1) {
		switch (role->dstate) {
		case DSTATE_INIT:
			if (!io_write_buf(sess, role->role.client, "@ERROR ",
			    sizeof("@ERROR ") - 1) ||
			    !io_write_line(sess, role->role.client, msg)) {
				ERR("io_write");
			}

			break;
		case DSTATE_CLIENT_CONTROL:
			/*
			 * Need to terminate the handshake so that we can send
			 * the error along.
			 */
			if (!daemon_finish_handshake(sess)) {
				ERR("daemon_finish_handshake");
			} else {
				assert(sess->mplex_writes);
				assert(role->dstate == DSTATE_RUNNING);
			}

			/* FALLTHROUGH */
		case DSTATE_RUNNING:
			if (!io_write_buf_tagged(sess, role->role.client, msg,
			    msgsz, IT_ERROR_XFER)) {
				ERR("io_write");
			} else if(!io_write_buf_tagged(sess, role->role.client,
			    "\n", 1, IT_ERROR_XFER)) {
				ERR("io_write");
			}

			break;
		default:
			assert(0 && "Unreachable");
		}

		free(msg);
	}
	va_end(ap);

	/*
	 * We may want to log this to the log file as well, but for now we'll
	 * settle on just making the client aware.
	 */
}

static void
daemon_configure_filter_type(struct daemon_role *role, const char *module,
    const char *fparam, enum rule_type type, bool is_file)
{
	const char *filter;
	int rc;

	if (!cfg_has_param(role->dcfg, module, fparam))
		return;

	rc = cfg_param_str(role->dcfg, module, fparam, &filter);
	assert(rc == 0);

	if (is_file)
		parse_file(filter, type, '\n');
	else
		parse_rule_words(filter, type, '\n');
}

int
daemon_configure_filters(struct sess *sess, const char *module)
{
	struct daemon_role *role;

	role = (void *)sess->role;

	daemon_configure_filter_type(role, module, "filter", RULE_NONE, false);
	daemon_configure_filter_type(role, module, "include from", RULE_INCLUDE,
	    true);
	daemon_configure_filter_type(role, module, "include", RULE_INCLUDE,
	    false);
	daemon_configure_filter_type(role, module, "exclude from", RULE_EXCLUDE,
	    true);
	daemon_configure_filter_type(role, module, "exclude", RULE_EXCLUDE,
	    false);

	return 1;
}

static long
parse_addr(sa_family_t family, const char *strmask, struct sockaddr *maskaddr)
{
	void *addr;

	if (family == AF_INET) {
		struct sockaddr_in *sin = (void *)maskaddr;

		addr = &sin->sin_addr;
	} else {
		struct sockaddr_in6 *sin6 = (void *)maskaddr;

		addr = &sin6->sin6_addr;
	}

	if (inet_pton(family, strmask, addr) != 1)
		return 0;

	maskaddr->sa_family = family;
	return 1;
}

static long
parse_mask(sa_family_t family, const char *strmask, struct sockaddr *maskaddr)
{
	const char *error;
	long long bits;

	/* A prefix length is unsigned decimal; IPv6 masks may start with ':'. */
	if (*strmask < '0' || *strmask > '9')
		return parse_addr(family, strmask, maskaddr);
	bits = strtonum(strmask, 0, family == AF_INET ? 32 : 128, &error);
	if (error == NULL) {
		uint8_t *addr;
		size_t addrsz, nbytes;
		int rem;

		if (family == AF_INET) {
			struct sockaddr_in *sin = (void *)maskaddr;

			addr = (uint8_t *)&sin->sin_addr;
			addrsz = sizeof(sin->sin_addr);
		} else {
			struct sockaddr_in6 *sin6 = (void *)maskaddr;

			addr = (uint8_t *)&sin6->sin6_addr;
			addrsz = sizeof(sin6->sin6_addr);
		}

		memset(addr, 0, addrsz);

		/*
		 * We can memset up until the last byte of the mask, then
		 * set the remainder manually.
		 */
		nbytes = (size_t)bits >> 3;

		/* Recalculate our last byte's worth, if any. */
		rem = bits & 0x07;

		memset(addr, 0xff, nbytes);
		if (rem != 0)
			addr[nbytes] = (uint8_t)(0xffU << (8 - rem));

		return 1;
	}

	/* Must be an address mask... */
	if (parse_addr(family, strmask, maskaddr))
		return 1;
	return 0;
}

static int
masked_match(char *host, struct sockaddr *addr)
{
	struct sockaddr_storage hostaddr, maskaddr;
	uint8_t *laddr, *maddr, *raddr;
	char *strmask;
	size_t addrsz;
	sa_family_t family;

	strmask = strrchr(host, '/');
	assert(strmask != NULL);
	*strmask = '\0';

	/* Validate the rule's own address family even for an opposite-family peer. */
	if (parse_addr(AF_INET, host, (struct sockaddr *)&hostaddr))
		family = AF_INET;
	else if (parse_addr(AF_INET6, host, (struct sockaddr *)&hostaddr))
		family = AF_INET6;
	else
		return -1;
	if (!parse_mask(family, strmask + 1, (struct sockaddr *)&maskaddr))
		return -1;
	if (family != addr->sa_family)
		return 0;

	if (family == AF_INET) {
		struct sockaddr_in *left, *right, *mask;

		left = (struct sockaddr_in *)&hostaddr;
		right = (struct sockaddr_in *)addr;
		mask = (struct sockaddr_in *)&maskaddr;

		laddr = (uint8_t *)&left->sin_addr;
		raddr = (uint8_t *)&right->sin_addr;
		maddr = (uint8_t *)&mask->sin_addr;
		addrsz = sizeof(left->sin_addr);
	} else {
		struct sockaddr_in6 *left, *right, *mask;

		left = (struct sockaddr_in6 *)&hostaddr;
		right = (struct sockaddr_in6 *)addr;
		mask = (struct sockaddr_in6 *)&maskaddr;

		laddr = (uint8_t *)&left->sin6_addr;
		raddr = (uint8_t *)&right->sin6_addr;
		maddr = (uint8_t *)&mask->sin6_addr;
		addrsz = sizeof(left->sin6_addr);
	}

	/* Finally, compare the two. */
	for (size_t i = 0; i < addrsz; i++) {
		if (((laddr[i] ^ raddr[i]) & maddr[i]) != 0)
			return 0;
	}

	return 1;
}

static int
daemon_connection_matches_one(const struct sess *sess, char *host)
{
	const struct daemon_role *role;
	const char *addr;

	role = (void *)sess->role;
	if (strrchr(host, '/') != NULL)
		return masked_match(host, role->client_sa);

	if (role->client_host[0] != '\0' &&
	    rmatch(host, role->client_host, 0) == 0)
		return 1;

	addr = &role->client_addr[0];
	return strcmp(host, addr) == 0;
}

enum host_list_result { HOST_EMPTY, HOST_MATCH, HOST_MISS, HOST_INVALID };

static enum host_list_result
daemon_connection_matches(const struct sess *sess, const char *list)
{
	char *host, *copy, *next;
	enum host_list_result result = HOST_EMPTY;

	if (list == NULL || *list == '\0')
		return HOST_EMPTY;
	copy = strdup(list);
	if (copy == NULL)
		return HOST_INVALID;
	next = copy;
	while ((host = strsep(&next, ", \t")) != NULL) {
		if (*host == '\0')
			continue;
		int match = daemon_connection_matches_one(sess, host);
		if (match < 0) {
			result = HOST_INVALID;
			break;
		}
		if (match)
			result = HOST_MATCH;
		else if (result == HOST_EMPTY)
			result = HOST_MISS;
	}
	free(copy);
	return result;
}

/* Validate both lists before applying the existing allow-first precedence. */
static const char *
daemon_host_rejection(const struct sess *sess, const char *allow, const char *deny)
{
	enum host_list_result a = daemon_connection_matches(sess, allow);
	if (a == HOST_INVALID)
		return "failed to process allow host list";
	enum host_list_result d = daemon_connection_matches(sess, deny);
	if (d == HOST_INVALID)
		return "failed to process deny host list";
	if (a != HOST_MATCH && d == HOST_MATCH)
		return "access denied by deny policy";
	if (a == HOST_MISS && d == HOST_EMPTY)
		return "access denied by allow policy";
	return NULL;
}

int
daemon_connection_allowed(struct sess *sess, const char *module)
{
	struct daemon_role *role = (void *)sess->role;
	const char *allow = NULL, *deny = NULL;

	if ((cfg_has_param(role->dcfg, module, "hosts allow") &&
	    cfg_param_str(role->dcfg, module, "hosts allow", &allow) != 0) ||
	    (cfg_has_param(role->dcfg, module, "hosts deny") &&
	    cfg_param_str(role->dcfg, module, "hosts deny", &deny) != 0)) {
		daemon_client_error(sess, "failed to read host lists");
		return 0;
	}
	const char *reason = daemon_host_rejection(sess, allow, deny);
	if (reason != NULL) {
		daemon_client_error(sess, "%s from %s [%s]", reason,
		    role->client_host, role->client_addr);
		return 0;
	}
	return 1;
}

/*
 * Return value of this one is reversed, as we're describing whether the
 * connection is being limited from happening or not.
 */
int
daemon_connection_limited(struct sess *sess, const char *module)
{
	struct daemon_role *role;
	const char *lockf;
	int max, rc;

	role = (void *)sess->role;
	if (cfg_param_int(role->dcfg, module, "max connections", &max) != 0) {
		ERRX("%s: 'max connections' invalid", module);
		return 1;
	}

	if (max < 0) {
		/* Disabled */
		daemon_client_error(sess,
		    "module '%s' is currently disabled", module);
		return 1;
	} else if (max == 0) {
		/* Unlimited allowed */
		return 0;
	}

	rc = cfg_param_str(role->dcfg, module, "lock file", &lockf);
	assert(rc == 0);

	if (*lockf == '\0') {
		ERR("%s: 'lock file' is empty with 'max connections' in place", module);
		return 1;
	}

	return !daemon_rangelock(sess, module, lockf, max);
}

int
daemon_fill_hostinfo(struct sess *sess, const char *module,
    const struct sockaddr *addr, socklen_t slen)
{
	struct daemon_role *role;
	int rc;

	role = (void *)sess->role;

	/*
	 * Nothing left to do here, nothing configured that needs reverse dns.
	 */
	if (!cfg_has_param(role->dcfg, module, "hosts allow") &&
	    !cfg_has_param(role->dcfg, module, "hosts deny"))
		return 1;

	if ((rc = getnameinfo(addr, slen, &role->client_host[0],
	    sizeof(role->client_host), NULL, 0, 0)) != 0) {
		daemon_client_error(sess, "%s: reverse dns lookup failed: %s",
		    module, gai_strerror(rc));
		return 0;
	}

	return 1;
}

static int
daemon_symlink_munge_filter(const char *link, char **outlink, enum fmode mode)
{

	if (mode == FARGS_SENDER) {
		/* Sender: de-munge */
		if (strncmp(link, RSYNCD_MUNGE_PREFIX,
		    sizeof(RSYNCD_MUNGE_PREFIX) - 1) != 0) {
			/* Nothing to de-munge, just return. */
			*outlink = NULL;
			return 0;
		}

		*outlink = strdup(link + sizeof(RSYNCD_MUNGE_PREFIX) - 1);
		if (*outlink == NULL) {
			ERR("strdup");
			return -1;
		}
	} else {
		/*
		 * Receiver: do the munge so that we can't be tricked into
		 * following it.
		 */
		if (asprintf(outlink, "%s%s", RSYNCD_MUNGE_PREFIX, link) == -1) {
			ERR("asprintf");
			return -1;
		}
	}

	return 0;
}

static int
daemon_symlink_sanitize_filter(const char *link, char **outlink,
    enum fmode mode)
{

	/*
	 * We have nothing to do if we're sending out; the damage was likely
	 * done when we received the link, and we can't exactly reverse it.
	 */
	if (mode == FARGS_SENDER) {
		*outlink = NULL;
		return (0);
	}

	/*
	 * For the receiver, we need to make the link safe by making it relative
	 * and stripping any bits that might make us jump outside of the module
	 * path.
	 */
	*outlink = make_safe_link(link);
	if (*outlink == NULL) {
		ERRX1("make_safe_link");
		return (ENOMEM);
	}

	return 0;
}

int
daemon_install_symlink_filter(struct sess *sess, const char *module,
    int chrooted)
{
	struct daemon_role *role;
	int munge;

	/* Munging default is inverse of chrooted. */
	munge = !chrooted;

	/*
	 * If we're not chrooted, we must install one of two filters: either
	 * munge symlinks is true and we need to install the munger filter, or
	 * it's false and we need to install the safety belt that strips leading
	 * '/' and sanitizes away anything that might make us escape the module
	 * path.
	 *
	 * If unspecified, "munge symlinks" defaults to false.
	 */
	role = (void *)sess->role;
	if (cfg_has_param(role->dcfg, module, "munge symlinks") &&
	    cfg_param_bool(role->dcfg, module, "munge symlinks", &munge) != 0) {
		daemon_client_error(sess, "%s: 'munge symlinks' invalid",
		    module);
		return 0;
	}

	/*
	 * If we're chrooted and not munging, we can just bail out now without
	 * installing a failure.  The user could still configure us for munging
	 * even in a chroot and we should honor it, and if we're not chrooted
	 * then we *have* to install some filter.
	 */
	if (!munge && chrooted)
		return 1;

	if (munge) {
		struct stat st;

		if (stat(RSYNCD_MUNGE_PREFIX, &st) == -1) {
			if (errno != ENOENT) {
				daemon_client_error(sess,
				    "%s: failed to stat munge dir", module);
				return 0;
			}
		} else if (S_ISDIR(st.st_mode)) {
			daemon_client_error(sess,
			    "%s: security violation: munger failure", module);
			return 0;
		}

		sess->symlink_filter = daemon_symlink_munge_filter;
	} else {
		sess->symlink_filter = daemon_symlink_sanitize_filter;
	}

	return 1;
}

int
daemon_limit_verbosity(struct sess *sess, const char *module)
{
	struct daemon_role *role;
	int max;

	role = (void *)sess->role;
	if (cfg_param_int(role->dcfg, module, "max verbosity", &max) != 0) {
		ERRX("%s: 'max verbosity' invalid", module);
		return 0;
	}

	verbose = MINIMUM(verbose, max);
	return 1;
}

void
daemon_normalize_path(const char *module, size_t modlen, char *path)
{
	size_t pathlen;

	/* module cannot be empty */
	if (modlen == 0)
		modlen = strlen(module);

	/* Search for <module>[/...] */
	if (strncmp(path, module, modlen) != 0 ||
	    (path[modlen] != '/' && path[modlen] != '\0'))
		return;

	/*
	 * If we just had <module> and not <module>/..., then we can
	 * just truncate it entirely.
	 */
	if (path[modlen] == '\0') {
		path[0] = '\0';
		return;
	}

	/*
	 * Strip the leading <module>/ prefix.  Any unprefixed paths are
	 * assumed to be relative to the module root anyways.
	 */
	pathlen = strlen(&path[modlen + 1]);
	memmove(&path[0], &path[modlen + 1],  pathlen + 1);
}

void
daemon_normalize_paths(const char *module, int argc, char *argv[])
{
	size_t modlen;

	modlen = strlen(module);
	for (int i = 0; i < argc; i++)
		daemon_normalize_path(module, modlen, argv[i]);
}

int
daemon_open_logfile(struct sess *sess, const char *logfile, bool printerr)
{
	if (logfile != NULL && *logfile == '\0')
		logfile = NULL;
	if (logfile != NULL) {
		FILE *fp;

		fp = fopen(logfile, "a");
		if (fp == NULL) {
			if (printerr)
				ERR("%s: fopen", logfile);
			return 0;
		}

		/*
		 * Logging infrastructure will take the FILE and close it if we
		 * switch away later.
		 */
		rsync_set_logfile(fp, sess);
	} else {
#ifdef __APPLE__
		struct daemon_role *role = (void *)sess->role;

		if (!role->socket_initiator) {
			fprintf(stderr,
			    "The syslog(3) facility is not currently available in the standalone rsyncd.\n"
			    "Falling back to logging to stdout.\n");
			rsync_set_logfile(stdout, sess);
			return 1;
		}
#endif
		rsync_set_logfile(NULL, sess);
	}

	return 1;
}

int
daemon_operation_allowed(struct sess *sess, const struct opts *opts,
    const char *module, int user_read_only)
{
	struct daemon_role *role;
	int deny;

	role = (void *)sess->role;
	if (!opts->sender) {
		/* Client wants to send files, check read only. */
		if (user_read_only != -1) {
			deny = user_read_only;
		} else if (cfg_param_bool(role->dcfg, module, "read only",
		    &deny) != 0) {
			ERRX("%s: 'read only' invalid", module);
			return 0;
		}
	} else {
		/* Client wants to receive files, check write only. */
		if (cfg_param_bool(role->dcfg, module, "write only",
		    &deny) != 0) {
			ERRX("%s: 'write only' invalid", module);
			return 0;
		}
	}

	if (deny) {
		daemon_client_error(sess, "module '%s' is %s-protected",
		    module, opts->sender ? "read" : "write");
	}

	return !deny;
}

static int
daemon_add_short_refuse(struct sess *sess, char **shopts,
    size_t *shoptlen, size_t *shoptsz, char shopt)
{
	char *chkopts = *shopts;

	/* Allocate on demand. */
	if (chkopts == NULL) {
		*shoptsz = UCHAR_MAX;
		chkopts = calloc(1, *shoptsz + 1);
		if (chkopts == NULL) {
			daemon_client_error(sess, "out of memory");
			return 0;
		}

		*shopts = chkopts;
	}

	if (strchr(chkopts, shopt) != NULL)
		return 1;

	assert(*shoptlen < *shoptsz);
	chkopts[(*shoptlen)++] = shopt;

	return 1;
}

#define	REFUSE_LONG_ALLOC_BATCH		(8)

static int
daemon_add_long_refuse(struct sess *sess, const struct bx_option_spec ***lopts,
    size_t *optlen, size_t *optsz, const struct bx_option_spec *opt)
{
	const struct bx_option_spec **chkopts = *lopts;

	if (*optlen == *optsz) {
		*optsz += REFUSE_LONG_ALLOC_BATCH;
		chkopts = reallocarray(*lopts, *optsz, sizeof(*chkopts));
		if (chkopts == NULL) {
			daemon_client_error(sess, "out of memory");
			return 0;
		}

		*lopts = chkopts;
	}

	for (size_t i = 0; i < *optlen; i++) {
		if (chkopts[i] == opt)
			return 1;
	}

	assert(*optlen < *optsz);
	chkopts[(*optlen)++] = opt;

	return 1;
}

static int
daemon_add_long_refuse_name(struct sess *sess, const struct bx_option_spec ***lopts,
    size_t *optlen, size_t *optsz, const char *name)
{
	for (size_t i = 0; i < rsync_options_count; i++) {
		const struct bx_option_spec *chkopt = &rsync_options[i];
		if (chkopt->long_name == NULL)
			continue;
		if (strcmp(chkopt->long_name, name) != 0)
			continue;

		return (daemon_add_long_refuse(sess, lopts, optlen, optsz,
		    chkopt));
	}

	return 1;
}

static int
daemon_can_refuse_short_wildcard(char option)
{
	static const char no_wildcard_shopts[] = { 'e', 'n', '0' };

	for (size_t i = 0; i < nitems(no_wildcard_shopts); i++) {
		if (option == no_wildcard_shopts[i])
			return 0;
	}

	return 1;
}

static int
daemon_can_refuse_long_wildcard(const char *option)
{
	static const char *no_wildcard_lopts[] = {
	    "server", "sender", "rsh", "out-format", "log-format",
	    "dry-run", "from0"
	};

	for (size_t i = 0; i < nitems(no_wildcard_lopts); i++) {
		if (strcmp(option, no_wildcard_lopts[i]) == 0)
			return 0;
	}

	return 1;
}

int
daemon_parse_refuse(struct sess *sess, const char *module)
{
	struct daemon_role *role;
	const char *refuse_cfg;
	const struct bx_option_spec **lopts;
	char *refused, *cursor, *shopts, *token;
	size_t loptlen, loptsz, shoptlen, shoptsz;
	int rc;
	bool explicit_archive = false;

	role = (void *)sess->role;
	if (!cfg_has_param(role->dcfg, module, "refuse options"))
		return 1;

	rc = cfg_param_str(role->dcfg, module, "refuse options", &refuse_cfg);
	assert(rc == 0);

	refused = strdup(refuse_cfg);
	if (refused == NULL) {
		daemon_client_error(sess, "out of memory");
		return 0;
	}

	loptlen = loptsz = 0;
	shoptlen = shoptsz = 0;
	lopts = NULL;
	shopts = NULL;
	cursor = refused;
	while ((token = strsep(&cursor, " ")) != NULL) {
		char shopt = 0;
		bool wildcard;

		/* Skip empty fields */
		if (token[0] == '\0')
			continue;

#define	SHORT_OPTION(token)	(isprint((unsigned char)token[0]) && \
    (token[1] == '\0' || (token[1] == '*' && token[2] == '\0')))

		if (SHORT_OPTION(token) && (token[1] != '*' ||
		    daemon_can_refuse_short_wildcard(token[0]))) {
			shopt = token[0];

			if (!daemon_add_short_refuse(sess, &shopts, &shoptlen,
			    &shoptsz, shopt)) {
				goto fail;
			}

			if (shopt == 'a' && token[1] == '\0')
				explicit_archive = true;

			/*
			 * We won't bother with the long option matching if it
			 * has a short option, just to save a little bit of
			 * memory and time.
			 */
			if (token[1] == '\0')
				continue;
		}

		wildcard = strchr(token, '*') != NULL;

		/* Check for explicit matches first */
		for (size_t i = 0; i < rsync_options_count; i++) {
			const struct bx_option_spec *chkopt = &rsync_options[i];
			if (chkopt->long_name == NULL)
				continue;
			if (rmatch(token, chkopt->long_name, 0) != 0)
				continue;

			/*
			 * See if we can avoid consuming a lopt spot.
			 */
			if (chkopt->id <= UCHAR_MAX) {
				if (wildcard &&
				    !daemon_can_refuse_short_wildcard(
				    chkopt->id))
					continue;
				if (chkopt->id == 'a' &&
				    strcmp(token, "archive") == 0)
					explicit_archive = true;
				if (!daemon_add_short_refuse(sess, &shopts,
				    &shoptlen, &shoptsz, chkopt->id)) {
					goto fail;
				}

				continue;
			} else if (wildcard &&
			    !daemon_can_refuse_long_wildcard(chkopt->long_name))
				continue;

			if (!daemon_add_long_refuse(sess, &lopts, &loptlen,
			    &loptsz, chkopt)) {
				goto fail;
			}
		}

		if (rmatch(token, "delete", 0) == 0) {
			if (!daemon_add_long_refuse_name(sess, &lopts, &loptlen,
			    &loptsz, "remove-sent-files") ||
			    !daemon_add_long_refuse_name(sess, &lopts, &loptlen,
			    &loptsz, "remove-source-files")) {
				goto fail;
			}
		}
	}

	if (shopts != NULL) {
		/*
		 * If we excluded -a explicitly rather than by wildcard, then
		 * we refuse all of the implied options as well.
		 */
		if (explicit_archive) {
			for (const char *shoptchk = "rlptgoD"; *shoptchk != '\0';
			    shoptchk++) {
				rc = daemon_add_short_refuse(sess, &shopts,
				    &shoptlen, &shoptsz, *shoptchk);

				assert(rc != 0);
			}
		} else if (strchr(shopts, 'a') == NULL) {
			/*
			 * If we refused any part of -a, then we need to refuse
			 * 'a' as well.
			 */
			for (const char *shoptchk = "rlptgoD"; *shoptchk != '\0';
			    shoptchk++) {
				if (strchr(shopts, *shoptchk) == NULL)
					continue;

				rc = daemon_add_short_refuse(sess, &shopts,
				    &shoptlen, &shoptsz,  'a');

				assert(rc != 0);
				/* We only need to refuse -a once */
				break;
			}
		}

		if (strchr(shopts, 'D') != NULL) {
			if (!daemon_add_long_refuse_name(sess, &lopts, &loptlen,
			    &loptsz, "devices") ||
			    !daemon_add_long_refuse_name(sess, &lopts, &loptlen,
			    &loptsz, "specials")) {
				goto fail;
			}
		}

		if (strchr(shopts, 'P') != NULL) {
			if (!daemon_add_long_refuse_name(sess, &lopts, &loptlen,
			    &loptsz, "partial") ||
			    !daemon_add_long_refuse_name(sess, &lopts, &loptlen,
			    &loptsz, "progress")) {
				goto fail;
			}
		}
	}

	free(refused);
	role->refused.refused_shopts = shopts;
	role->refused.refused_lopts = lopts;
	role->refused.refused_loptsz = loptlen;
	return 1;
fail:
	free(refused);
	free(shopts);
	free(lopts);
	return 0;
}

static int
daemon_rangelock(struct sess *sess, const char *module, const char *lockf,
    int max)
{
	struct flock rlock = {
		.l_start = 0,
		.l_len = 0,
		.l_type = F_WRLCK,
		.l_whence = SEEK_SET,
	};
	struct daemon_role *role;
	int fd, rc;

	role = (void *)sess->role;
	fd = bx_fd_open_cloexec(lockf, O_WRONLY | O_CREAT, 0644);
	if (fd == -1) {
		daemon_client_error(sess, "%s: failed to open the lock file",
		    module);
		return 0;
	}

	/*
	 * We naturally can't guarantee a specific slot, so search the entire
	 * space until we find an open one.
	 */
	for (int i = 0; i < max; i++) {
		rlock.l_start = CONNLOCK_START(i);
		rlock.l_len = CONNLOCK_SIZE(i);

		rc = fcntl(fd, F_SETLK, &rlock);
		if (rc == -1 && errno != EAGAIN) {
			/*
			 * We won't alert the client on these, apparently.
			 */
			ERR("%s: lock fcntl", lockf);
			break;
		} else if (rc == -1) {
			continue;
		}

		/* Success! Stash the fd. */
		role->lockfd = fd;
		return 1;
	}

	daemon_client_error(sess, "%s: too many connections (%d max)", module,
	    max);
	close(fd);
	return 0;
}

int
daemon_setup_logfile(struct sess *sess, const char *module)
{
	struct daemon_role *role;
	const char *logfile;
	int rc;
	bool syslog = false;

	role = (void *)sess->role;
	logfile = NULL;
	if (cfg_has_param(role->dcfg, module, "log file")) {
		rc = cfg_param_str(role->dcfg, module, "log file", &logfile);
		assert(rc == 0);
	}

	if (logfile == NULL || *logfile == '\0')
		return 1;

	role->using_logfile = true;
	if (!daemon_open_logfile(sess, logfile, false)) {
		/* Just fallback to syslog on error. */
		if (!daemon_open_logfile(sess, NULL, false))
			return 0;

		syslog = true;
	}

	/* Setup syslog facility, if we ended up with syslog. */
	if (syslog) {
		const char *facility;

		rc = cfg_param_str(role->dcfg, module, "syslog facility",
		    &facility);
		assert(rc == 0);

		if (rsync_set_logfacility(facility) != 0) {
			ERRX1("%s: 'syslog facility' does not exist: %s",
			    module, facility);
			return 0;
		}
	}

	return 1;
}
