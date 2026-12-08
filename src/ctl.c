/* Control socket: newline-delimited JSON, herdr-style.
 *   request : {"id":"1","method":"pane.list","params":{}}
 *   success : {"id":"1","result":{...}}
 *   error   : {"id":"1","error":{"code":"not_found","message":"..."}}
 *   events  : {"event":"pane.agent_status_changed","pane_id":3,...}  (after events.subscribe)
 */
#include "asterm.h"
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

typedef struct {
    int fd;
    Buf in, out;
    bool sub;
    /* pending agent.wait */
    char *wait_id;
    int wait_pane;
    char wait_until[16];
    uint64_t wait_deadline;
} Client;

static int lfd = -1;
static char sock_path[256];
static Client clients[32];
static int nclients;

const char *ctl_path(void) { return sock_path; }

static void sock_dir(char *out, size_t n) {
    const char *rt = getenv("XDG_RUNTIME_DIR");
    snprintf(out, n, "%s/asterm", rt && *rt ? rt : "/tmp");
}

int ctl_listen(void) {
    char dir[200];
    sock_dir(dir, sizeof dir);
    mkdir(dir, 0700);
    snprintf(sock_path, sizeof sock_path, "%s/asterm-%d.sock", dir, getpid());
    unlink(sock_path);
    lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "%s", sock_path);
    if (bind(lfd, (struct sockaddr *)&a, sizeof a) < 0 || listen(lfd, 8) < 0) {
        fprintf(stderr, "asterm: control socket disabled: %s\n", strerror(errno));
        close(lfd);
        lfd = -1;
        return -1;
    }
    chmod(sock_path, 0600);
    return lfd;
}

void ctl_shutdown(void) {
    if (lfd >= 0) { close(lfd); unlink(sock_path); }
}

static void client_close(int i) {
    close(clients[i].fd);
    free(clients[i].in.s);
    free(clients[i].out.s);
    free(clients[i].wait_id);
    clients[i] = clients[--nclients];
}

void ctl_accept(void) {
    for (;;) {
        int fd = accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) return;
        if (nclients >= (int)ARRLEN(clients)) { close(fd); continue; }
        clients[nclients++] = (Client){.fd = fd};
    }
}

void ctl_add_fds(struct pollfd *pfd, int *n, int max) {
    if (lfd >= 0 && *n < max) pfd[(*n)++] = (struct pollfd){lfd, POLLIN, 0};
    for (int i = 0; i < nclients && *n < max; i++)
        pfd[(*n)++] = (struct pollfd){clients[i].fd, POLLIN | (clients[i].out.n ? POLLOUT : 0), 0};
}

static void flush_client(Client *c) {
    while (c->out.n) {
        ssize_t w = write(c->fd, c->out.s, c->out.n);
        if (w <= 0) return;
        memmove(c->out.s, c->out.s + w, c->out.n - w);
        c->out.n -= w;
    }
}

static void send_line(Client *c, Buf *b) {
    buf_put(&c->out, b->s, b->n);
    buf_put(&c->out, "\n", 1);
    flush_client(c);
}

static void reply_err(Client *c, const char *id, const char *code, const char *msg) {
    Buf b = {0};
    buf_puts(&b, "{\"id\":");
    buf_json_str(&b, id);
    buf_puts(&b, ",\"error\":{\"code\":");
    buf_json_str(&b, code);
    buf_puts(&b, ",\"message\":");
    buf_json_str(&b, msg);
    buf_puts(&b, "}}");
    send_line(c, &b);
    free(b.s);
}

static void reply_ok(Client *c, const char *id, const char *result_json) {
    Buf b = {0};
    buf_puts(&b, "{\"id\":");
    buf_json_str(&b, id);
    buf_puts(&b, ",\"result\":");
    buf_puts(&b, result_json ? result_json : "{}");
    buf_puts(&b, "}");
    send_line(c, &b);
    free(b.s);
}

static void pane_json(Buf *b, Pane *p) {
    Term *t = pane_term(p);
    buf_printf(b, "{\"pane_id\":%d,\"tab_id\":%d,\"focused\":%s,\"title\":", pane_id(p), pane_tab_id(p), pane_focused(p) ? "true" : "false");
    buf_json_str(b, t->title);
    buf_puts(b, ",\"cwd\":");
    buf_json_str(b, t->cwd);
    buf_printf(b, ",\"cols\":%d,\"rows\":%d,\"pid\":%d,\"agent\":{\"state\":", t->cols, t->rows, (int)t->pid);
    buf_json_str(b, pane_agent_state(p));
    buf_puts(b, ",\"agent\":");
    buf_json_str(b, pane_agent_name(p));
    buf_puts(b, ",\"message\":");
    buf_json_str(b, pane_agent_msg(p));
    buf_puts(b, "}}");
}

static bool state_matches(const char *state, const char *until) {
    if (!strcmp(until, "done") || !strcmp(until, "idle")) return !strcmp(state, "done") || !strcmp(state, "idle");
    return !strcmp(state, until);
}

static const char *key_seq(const char *k) {
    static const struct { const char *n, *s; } map[] = {
        {"enter", "\r"}, {"return", "\r"}, {"tab", "\t"}, {"esc", "\033"}, {"escape", "\033"},
        {"backspace", "\177"}, {"space", " "}, {"up", "\033[A"}, {"down", "\033[B"}, {"right", "\033[C"},
        {"left", "\033[D"}, {"home", "\033[H"}, {"end", "\033[F"}, {"pageup", "\033[5~"}, {"pagedown", "\033[6~"},
        {"delete", "\033[3~"}, {"shift+tab", "\033[Z"},
    };
    for (size_t i = 0; i < ARRLEN(map); i++)
        if (!strcasecmp(k, map[i].n)) return map[i].s;
    return NULL;
}

static Pane *param_pane(JVal *params) {
    int id = (int)json_num(params, "pane_id", 0);
    return id ? app_pane_by_id(id) : app_focused();
}

static void handle(Client *c, const char *line) {
    JVal *req = json_parse(line);
    const char *id = json_str(req, "id", "");
    const char *m = json_str(req, "method", "");
    JVal *params = json_get(req, "params");
    char idbuf[64];
    snprintf(idbuf, sizeof idbuf, "%s", id);
    JVal *idv = json_get(req, "id");
    if (idv && idv->type == J_NUM) snprintf(idbuf, sizeof idbuf, "%g", idv->num);
    id = idbuf;
    Buf r = {0};

    if (!strcmp(m, "ping")) {
        reply_ok(c, id, "{\"type\":\"pong\",\"app\":\"asterm\",\"version\":\"0.1\"}");
    } else if (!strcmp(m, "pane.list") || !strcmp(m, "agent.list") || !strcmp(m, "session.snapshot")) {
        Pane *ps[256];
        int n = app_list_panes(ps, 256);
        buf_puts(&r, "{\"panes\":[");
        for (int i = 0; i < n; i++) {
            if (i) buf_puts(&r, ",");
            pane_json(&r, ps[i]);
        }
        buf_puts(&r, "]}");
        reply_ok(c, id, r.s);
    } else if (!strcmp(m, "pane.get")) {
        Pane *p = param_pane(params);
        if (!p) reply_err(c, id, "not_found", "pane not found");
        else { pane_json(&r, p); reply_ok(c, id, r.s); }
    } else if (!strcmp(m, "pane.read")) {
        Pane *p = param_pane(params);
        if (!p) { reply_err(c, id, "not_found", "pane not found"); goto out; }
        Term *t = pane_term(p);
        const char *src = json_str(params, "source", "visible");
        int lines = (int)json_num(params, "lines", 0);
        int64_t r0 = t->scrolled, r1 = t->scrolled + t->rows - 1;
        if (!strcmp(src, "recent") || !strcmp(src, "all")) {
            r0 = !strcmp(src, "all") ? term_abs_top(t) : MAX(term_abs_top(t), r1 - (lines ? lines : 200) + 1);
        } else if (lines) r0 = MAX(r0, r1 - lines + 1);
        char *text = term_text(t, r0, 0, r1, t->cols - 1, false);
        /* trim trailing blank lines */
        size_t n = strlen(text);
        while (n && (text[n - 1] == '\n' || text[n - 1] == ' ')) text[--n] = 0;
        buf_puts(&r, "{\"text\":");
        buf_json_str(&r, text);
        buf_puts(&r, "}");
        free(text);
        reply_ok(c, id, r.s);
    } else if (!strcmp(m, "pane.send_text")) {
        Pane *p = param_pane(params);
        if (!p) { reply_err(c, id, "not_found", "pane not found"); goto out; }
        const char *text = json_str(params, "text", "");
        term_write(pane_term(p), text, strlen(text));
        reply_ok(c, id, NULL);
    } else if (!strcmp(m, "pane.send_keys")) {
        Pane *p = param_pane(params);
        if (!p) { reply_err(c, id, "not_found", "pane not found"); goto out; }
        JVal *keys = json_get(params, "keys");
        for (JVal *k = keys && keys->type == J_ARR ? keys->kids : NULL; k; k = k->next) {
            if (k->type != J_STR) continue;
            const char *s = key_seq(k->str);
            char tmp[2];
            if (!s && !strncasecmp(k->str, "ctrl+", 5) && strlen(k->str) == 6) {
                tmp[0] = (k->str[5] | 0x20) - 'a' + 1;
                tmp[1] = 0;
                s = tmp;
            }
            if (!s) s = k->str;
            term_write(pane_term(p), s, strlen(s));
        }
        reply_ok(c, id, NULL);
    } else if (!strcmp(m, "pane.split")) {
        Pane *p = param_pane(params);
        const char *d = json_str(params, "direction", "auto");
        int dir = !strcmp(d, "right") ? 1 : !strcmp(d, "down") ? 2 : 0;
        int nid = app_split(p, dir, json_str(params, "cmd", NULL), json_str(params, "cwd", NULL));
        if (nid < 0) reply_err(c, id, "failed", "split failed");
        else { buf_printf(&r, "{\"pane_id\":%d}", nid); reply_ok(c, id, r.s); }
    } else if (!strcmp(m, "tab.create") || !strcmp(m, "workspace.create")) {
        int nid = app_new_tab(json_str(params, "cmd", NULL), json_str(params, "cwd", NULL), json_str(params, "label", NULL));
        Pane *np = app_pane_by_id(nid);
        buf_printf(&r, "{\"pane_id\":%d,\"tab_id\":%d}", nid, np ? pane_tab_id(np) : 0);
        reply_ok(c, id, r.s);
    } else if (!strcmp(m, "pane.close")) {
        Pane *p = param_pane(params);
        if (!p) { reply_err(c, id, "not_found", "pane not found"); goto out; }
        app_close_pane(p);
        reply_ok(c, id, NULL);
    } else if (!strcmp(m, "pane.focus")) {
        Pane *p = param_pane(params);
        if (!p) { reply_err(c, id, "not_found", "pane not found"); goto out; }
        app_focus_pane(p);
        reply_ok(c, id, NULL);
    } else if (!strcmp(m, "pane.report_agent")) {
        Pane *p = param_pane(params);
        if (!p) { reply_err(c, id, "not_found", "pane not found"); goto out; }
        const char *st = json_str(params, "state", "unknown");
        if (strcmp(st, "idle") && strcmp(st, "working") && strcmp(st, "blocked") && strcmp(st, "done") && strcmp(st, "unknown")) {
            reply_err(c, id, "invalid_params", "state must be idle|working|blocked|done|unknown");
            goto out;
        }
        pane_report_agent(p, st, json_str(params, "agent", ""), json_str(params, "message", ""));
        reply_ok(c, id, NULL);
    } else if (!strcmp(m, "agent.wait") || !strcmp(m, "agent.prompt")) {
        Pane *p = param_pane(params);
        if (!p) { reply_err(c, id, "not_found", "pane not found"); goto out; }
        JVal *w = params;
        if (!strcmp(m, "agent.prompt")) {
            const char *text = json_str(params, "text", "");
            term_paste(pane_term(p), text);
            term_write(pane_term(p), "\r", 1);
            pane_report_agent(p, "working", pane_agent_name(p), "");
            w = json_get(params, "wait");
            if (!w) { reply_ok(c, id, NULL); goto out; }
        }
        const char *until = json_str(w, "until", "done");
        if (state_matches(pane_agent_state(p), until) && strcmp(m, "agent.prompt")) {
            buf_puts(&r, "{\"state\":");
            buf_json_str(&r, pane_agent_state(p));
            buf_puts(&r, "}");
            reply_ok(c, id, r.s);
            goto out;
        }
        free(c->wait_id);
        c->wait_id = xstrdup(id);
        c->wait_pane = pane_id(p);
        snprintf(c->wait_until, sizeof c->wait_until, "%s", until);
        double to = json_num(w, "timeout_ms", 0);
        c->wait_deadline = to > 0 ? now_ms() + (uint64_t)to : 0;
    } else if (!strcmp(m, "notification.show")) {
        app_notify(json_str(params, "title", "asterm"), json_str(params, "body", ""));
        reply_ok(c, id, NULL);
    } else if (!strcmp(m, "events.subscribe")) {
        c->sub = true;
        reply_ok(c, id, "{\"subscribed\":true}");
    } else {
        reply_err(c, id, "unknown_method", m);
    }
out:
    free(r.s);
    json_free(req);
}

void ctl_handle(struct pollfd *pfd, int n) {
    for (int k = 0; k < n; k++) {
        if (pfd[k].fd == lfd) { if (pfd[k].revents & POLLIN) ctl_accept(); continue; }
        for (int i = 0; i < nclients; i++) {
            Client *c = &clients[i];
            if (c->fd != pfd[k].fd || !pfd[k].revents) continue;
            if (pfd[k].revents & POLLOUT) flush_client(c);
            if (pfd[k].revents & (POLLIN | POLLHUP | POLLERR)) {
                char b[8192];
                ssize_t r = read(c->fd, b, sizeof b);
                if (r <= 0) { client_close(i); break; }
                buf_put(&c->in, b, r);
                char *nl;
                while (c->in.s && (nl = memchr(c->in.s, '\n', c->in.n))) {
                    *nl = 0;
                    if (nl > c->in.s) handle(c, c->in.s);
                    size_t used = nl + 1 - c->in.s;
                    memmove(c->in.s, nl + 1, c->in.n - used);
                    c->in.n -= used;
                }
                if (c->in.n > (1u << 20)) { client_close(i); break; }
            }
            break;
        }
    }
}

void ctl_emit(const char *type, int pane, const char *extra) {
    Buf b = {0};
    buf_puts(&b, "{\"event\":");
    buf_json_str(&b, type);
    buf_printf(&b, ",\"pane_id\":%d%s%s}", pane, extra ? "," : "", extra ? extra : "");
    for (int i = 0; i < nclients; i++)
        if (clients[i].sub) send_line(&clients[i], &b);
    free(b.s);
}

void ctl_agent_changed(int pid) {
    Pane *p = app_pane_by_id(pid);
    const char *st = p ? pane_agent_state(p) : "unknown";
    Buf b = {0};
    buf_puts(&b, "\"state\":");
    buf_json_str(&b, st);
    buf_puts(&b, ",\"agent\":");
    buf_json_str(&b, p ? pane_agent_name(p) : "");
    ctl_emit("pane.agent_status_changed", pid, b.s);
    free(b.s);
    for (int i = 0; i < nclients; i++) {
        Client *c = &clients[i];
        if (c->wait_id && c->wait_pane == pid && (!p || state_matches(st, c->wait_until))) {
            Buf r = {0};
            buf_puts(&r, "{\"state\":");
            buf_json_str(&r, st);
            buf_puts(&r, "}");
            if (p) reply_ok(c, c->wait_id, r.s);
            else reply_err(c, c->wait_id, "not_found", "pane closed");
            free(r.s);
            free(c->wait_id);
            c->wait_id = NULL;
        }
    }
}

void ctl_tick(void) {
    uint64_t now = now_ms();
    for (int i = 0; i < nclients; i++) {
        Client *c = &clients[i];
        if (c->wait_id && c->wait_deadline && now >= c->wait_deadline) {
            reply_err(c, c->wait_id, "timeout", "wait timed out");
            free(c->wait_id);
            c->wait_id = NULL;
        }
    }
}

/* ===================================================================== client */
static int connect_sock(void) {
    char path[300] = "";
    const char *env = getenv("ASTERM_SOCKET");
    if (env && *env) snprintf(path, sizeof path, "%s", env);
    else {
        /* newest socket in the runtime dir */
        char dir[200];
        sock_dir(dir, sizeof dir);
        DIR *d = opendir(dir);
        time_t best = 0;
        struct dirent *e;
        while (d && (e = readdir(d))) {
            if (strncmp(e->d_name, "asterm-", 7)) continue;
            char p[512];
            struct stat st;
            snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
            if (stat(p, &st) == 0 && S_ISSOCK(st.st_mode) && st.st_mtime >= best) {
                best = st.st_mtime;
                snprintf(path, sizeof path, "%s", p);
            }
        }
        if (d) closedir(d);
    }
    if (!*path) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) { close(fd); return -1; }
    return fd;
}

static bool is_number(const char *s) {
    if (!*s) return false;
    char *e;
    strtod(s, &e);
    return !*e;
}

int ctl_client_main(int argc, char **argv) {
    if (argc < 1 || !strcmp(argv[0], "-h") || !strcmp(argv[0], "--help")) {
        puts("usage: asterm ctl <method> [key=value ...] | asterm ctl <method> --json '{...}'\n"
             "methods: ping pane.list pane.get pane.read pane.send_text pane.send_keys pane.split\n"
             "         pane.close pane.focus pane.report_agent agent.list agent.wait agent.prompt\n"
             "         tab.create notification.show events.subscribe\n"
             "pane_id defaults to $ASTERM_PANE_ID. keys=enter,ctrl+c is sent as an array.\n"
             "examples:\n"
             "  asterm ctl pane.read source=recent lines=50\n"
             "  asterm ctl pane.report_agent state=blocked agent=claude message='needs approval'\n"
             "  asterm ctl agent.wait pane_id=3 until=done timeout_ms=600000\n"
             "  asterm ctl agent.prompt pane_id=3 text='run the tests' wait.until=done");
        return 0;
    }
    int fd = connect_sock();
    if (fd < 0) { fprintf(stderr, "asterm ctl: cannot connect (is asterm running? set ASTERM_SOCKET)\n"); return 1; }
    Buf b = {0};
    buf_puts(&b, "{\"id\":\"1\",\"method\":");
    buf_json_str(&b, argv[0]);
    buf_puts(&b, ",\"params\":");
    if (argc >= 3 && !strcmp(argv[1], "--json")) buf_puts(&b, argv[2]);
    else {
        buf_puts(&b, "{");
        bool first = true, have_pane = false, have_wait = false;
        Buf wait = {0};
        for (int i = 1; i < argc; i++) {
            char *eq = strchr(argv[i], '=');
            if (!eq) continue;
            *eq = 0;
            const char *k = argv[i], *v = eq + 1;
            if (!strcmp(k, "pane_id")) have_pane = true;
            Buf *dst = &b;
            bool *f = &first;
            bool wfirst = !have_wait;
            if (!strncmp(k, "wait.", 5)) { dst = &wait; k += 5; f = &wfirst; have_wait = true; }
            if (!*f) buf_puts(dst, ",");
            *f = false;
            buf_json_str(dst, k);
            buf_puts(dst, ":");
            if (!strcmp(k, "keys")) {
                buf_puts(dst, "[");
                char *save, *copy = xstrdup(v);
                bool kf = true;
                for (char *t = strtok_r(copy, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
                    if (!kf) buf_puts(dst, ",");
                    kf = false;
                    buf_json_str(dst, t);
                }
                free(copy);
                buf_puts(dst, "]");
            } else if (is_number(v) && strcmp(k, "text") && strcmp(k, "message") && strcmp(k, "title") && strcmp(k, "body")) buf_puts(dst, v);
            else buf_json_str(dst, v);
        }
        const char *env_pane = getenv("ASTERM_PANE_ID");
        if (!have_pane && env_pane && *env_pane) {
            buf_printf(&b, "%s\"pane_id\":%s", first ? "" : ",", env_pane);
            first = false;
        }
        if (have_wait) {
            buf_printf(&b, "%s\"wait\":{%s}", first ? "" : ",", wait.s);
        }
        free(wait.s);
        buf_puts(&b, "}");
    }
    buf_puts(&b, "}\n");
    if (write(fd, b.s, b.n) != (ssize_t)b.n) return 1;
    free(b.s);
    bool stream = !strcmp(argv[0], "events.subscribe");
    Buf in = {0};
    char rb[65536];
    int rc = 0;
    for (;;) {
        ssize_t n = read(fd, rb, sizeof rb);
        if (n <= 0) break;
        buf_put(&in, rb, n);
        char *nl;
        while (in.s && (nl = memchr(in.s, '\n', in.n))) {
            *nl = 0;
            JVal *v = json_parse(in.s);
            JVal *err = json_get(v, "error");
            JVal *res = json_get(v, "result");
            if (err) { fprintf(stderr, "error: %s: %s\n", json_str(err, "code", ""), json_str(err, "message", "")); rc = 1; }
            else if (res && json_get(res, "text") && !stream) fputs(json_str(res, "text", ""), stdout), fputc('\n', stdout);
            else puts(in.s);
            fflush(stdout);
            json_free(v);
            size_t used = nl + 1 - in.s;
            memmove(in.s, nl + 1, in.n - used);
            in.n -= used;
            if (!stream) { close(fd); return rc; }
        }
    }
    close(fd);
    return rc;
}
