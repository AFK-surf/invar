# The loopback server e2e.sh's harness loads (the emulator reaches it at 10.0.2.2:8765): pages that set and read a
# cookie and localStorage (each read put in the page's title, which the browser's state says), a slow page, a clear
# one, new windows, a download sent as an attachment with an unsafe name, a page to find in. Each request logged with
# the cookie it came with. Loopback alone.
import http.server, socketserver, sys, time, urllib.parse
PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8765
LOG = open(sys.argv[2] if len(sys.argv) > 2 else "server.log", "a", buffering=1)

def page(body, title=''):
    return ('<!doctype html><html><head><meta name="viewport" content="width=device-width">'
            '<title>%s</title></head><body>%s</body></html>' % (title, body)).encode()

class H(http.server.BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    def log_message(self, *a):
        pass
    def send(self, code, body, ctype='text/html; charset=utf-8', extra=()):
        self.send_response(code)
        self.send_header('Content-Type', ctype)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Cache-Control', 'no-store')
        for k, v in extra:
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(body)
    def do_GET(self):
        u = urllib.parse.urlparse(self.path)
        q = dict(urllib.parse.parse_qsl(u.query))
        LOG.write('%s %s cookie=%r\n' % (time.strftime('%H:%M:%S'), self.path, self.headers.get('Cookie')))
        if u.path == '/set':
            a = q.get('a', '')
            js = ("localStorage.setItem('who','%s');document.title='set cookie='+document.cookie+' ls='+localStorage.getItem('who');" % a)
            self.send(200, page('<script>%s</script>set %s' % (js, a)), extra=[('Set-Cookie', 'who=%s; Max-Age=86400; Path=/' % a)])
        elif u.path == '/read':
            js = "document.title='read cookie='+document.cookie+' ls='+(localStorage.getItem('who')||'');"
            self.send(200, page('<script>%s</script>read' % js))
        elif u.path == '/slow':
            self.send_response(200)
            self.send_header('Content-Type', 'text/html; charset=utf-8')
            self.send_header('Content-Length', str(10 * 2048 + 64))
            self.end_headers()
            try:
                self.wfile.write(b'<!doctype html><html><body>' + b' ' * 37)
                for i in range(10):
                    time.sleep(1.0)
                    self.wfile.write(b'x' * 2048)
                    self.wfile.flush()
            except Exception:
                LOG.write('slow: client went away\n')
        elif u.path == '/clear':
            self.send(200, b'<!doctype html><html style="background:transparent"><body style="background:transparent"></body></html>')
        elif u.path == '/tab':
            def box(top, inner):
                return ('<div style="position:fixed;left:0;top:%d%%;width:100%%;height:25%%">%s</div>' % (top, inner))
            full = 'style="display:block;width:100%;height:100%;background:#ccc"'
            body = (box(0, '<a target="_blank" href="/popped?from=link" %s>link</a>' % full)
                    + box(25, '<div onclick="window.open(\'/opened?from=script\',\'_blank\')" %s>button</div>' % full)
                    + box(50, '<a target="_blank" href="https://app.zone.example/cb?code=1" %s>zone</a>' % full)
                    + box(75, '<a target="_blank" href="data:text/html,hi" %s>data</a>' % full)
                    + '<script>setTimeout(function(){var w=window.open("/opened?from=nogesture","_blank");'
                    'document.title="nogesture="+(w?"opened":"blocked");},300)</script>')
            self.send(200, page(body, 'tab'))
        elif u.path in ('/popped', '/opened'):
            self.send(200, page('popped', 'popped'))
        elif u.path == '/dl':
            self.send(200, page('<script>setTimeout(function(){location.href="/file?k=secret"},200)</script>dl', 'dl'))
        elif u.path == '/file':
            self.send(200, b'MZ' + b'\0' * 4096, ctype='application/octet-stream',
                      extra=[('Content-Disposition', "attachment; filename=\"x.bin\"; filename*=UTF-8''..%2F..%2Fdata%2Finvoice%E2%80%AEgpj.exe")])
        elif u.path == '/find':
            self.send(200, page('<p>a needle here, a Needle there, and NEEDLE again; no other.</p>', 'find'))
        else:
            self.send(404, page('no'))

class S(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True
S(('127.0.0.1', PORT), H).serve_forever()
