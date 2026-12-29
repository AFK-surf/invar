# The loopback server e2e.sh's harness loads (the device reaches it at localhost:8765 through `adb reverse`, a secure
# context, so that Cache Storage and service workers are there): pages that set and read a cookie, localStorage, Cache
# Storage and a service worker (each read put in the page's title, which the browser's state says), a slow page, a clear
# one, new windows, a download sent as an attachment with an unsafe name, a page to find in. Each request logged with
# the cookie it came with. Loopback alone.
import http.server, socketserver, sys, time, urllib.parse
PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8765
LOG_PATH = sys.argv[2] if len(sys.argv) > 2 else "server.log"


class LOG:
    # (opened at each line: a log deleted meanwhile, a build's, is made anew)
    @staticmethod
    def write(line):
        with open(LOG_PATH, "a") as f:
            f.write(line)

# What a page reads of its origin's data: "cookie=… ls=… cache=… sw=N" (service workers registered; "na" none there).
READ_ALL = ("async function readAll(){var r=await caches.match('/x');var cv=r?await r.text():'';"
            "var n=navigator.serviceWorker?(await navigator.serviceWorker.getRegistrations()).length:'na';"
            "return 'cookie='+document.cookie+' ls='+(localStorage.getItem('who')||'')+' cache='+cv+' sw='+n;}")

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
            # (cookie, localStorage, Cache Storage and a service worker: the page's title says them once all are set)
            a = q.get('a', '')
            js = ("(async function(){try{localStorage.setItem('who','%s');"
                  "var c=await caches.open('c');await c.put('/x',new Response('%s'));"
                  "var sw=navigator.serviceWorker?(await navigator.serviceWorker.register('/sw.js'),1):'na';"
                  "document.title='set '+(await readAll());}catch(e){document.title='set error '+e;}})();" % (a, a))
            self.send(200, page('<script>%s%s</script>set %s' % (READ_ALL, js, a)),
                      extra=[('Set-Cookie', 'who=%s; Max-Age=86400; Path=/' % a)])
        elif u.path == '/read':
            js = ("(async function(){try{document.title='read '+(await readAll());}"
                  "catch(e){document.title='read error '+e;}})();")
            self.send(200, page('<script>%s%s</script>read' % (READ_ALL, js)))
        elif u.path == '/sw.js':
            self.send(200, b"self.addEventListener('fetch',function(){});", ctype='text/javascript')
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
        elif u.path == '/held':
            # (never answered, till the client goes away or half a minute is over)
            time.sleep(30)
        elif u.path == '/cut':
            # (its first part alone, and the connection closed right after)
            self.send_response(200)
            self.send_header('Content-Type', 'text/html; charset=utf-8')
            self.send_header('Content-Length', '90000')
            self.end_headers()
            self.wfile.write(b'<!doctype html><html><head><title>cut</title></head><body>' + b'x' * 4000)
            self.close_connection = True
        elif u.path == '/redir':
            self.send(302, b'', extra=[('Location', q.get('to', '/clear'))])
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
        elif u.path == '/inset':
            time.sleep(int(q.get('delay', '0')) / 1000.0)
            k = q.get('kind', 'plain')
            css = {
                'plain': '',
                'full': 'html,body{height:100%}',
                'wrap': 'html,body{height:100%}.w{min-height:100%;position:relative}',
                'flex': 'html,body{height:100%}body{display:flex;flex-direction:column}.w{flex:1 0 auto}',
                'float': '.w{float:left;width:100%}',
                'abs': '.w{position:absolute;top:0;left:0;right:0}',
                'hflex': 'html{display:flex}body{flex:1}',
                'own': 'html::after{content:"m";position:fixed;top:0;left:0;right:0}',
                'adopts': '',
            }[k]
            img = ('<img src="/img?ms=%s&n=%s" width="1" height="1" style="position:absolute;top:0">'
                   % (q['img'], q.get('n', ''))) if q.get('img') else ''
            js = ('<script>addEventListener("load",function(){setTimeout(function(){'
                  'document.adoptedStyleSheets=[new CSSStyleSheet()]},400)})</script>') if k == 'adopts' else ''
            body = ('<!doctype html><html><head><meta name="viewport" content="width=device-width,initial-scale=1">'
                    '<title>inset</title><style>body{margin:0}%s</style>'
                    '<script>window.__resizes=0;addEventListener("load",function(){window.__resizes=0;'
                    'addEventListener("resize",function(){window.__resizes++;});});</script>'
                    '</head><body><div class="w">'
                    '<div style="height:2000px;background:linear-gradient(#eee,#ccc)">x</div>'
                    '<button id="last" style="display:block;width:100%%;height:48px;border:0;margin:0">last</button>'
                    '</div>%s%s</body></html>' % (css, img, js)).encode()
            self.send(200, body)
        elif u.path == '/img':
            time.sleep(int(q.get('ms', '0')) / 1000.0)
            self.send(200,
                      b'GIF89a\x01\x00\x01\x00\x80\x00\x00\x00\x00\x00\xff\xff\xff!\xf9\x04\x01\x00\x00\x00\x00,'
                      b'\x00\x00\x00\x00\x01\x00\x01\x00\x00\x02\x02D\x01\x00;',
                      ctype='image/gif')
        elif u.path == '/snap':
            cards = ''.join(
                '<div style="margin:12px;padding:12px;border-radius:12px;background:#e62e5c;color:#fff">'
                '<svg width="80" height="32"><rect width="80" height="32" fill="#e62e5c"/></svg></div>'
                for _ in range(24)
            )
            body = ('<!doctype html><html><head><meta name="viewport" content="width=device-width">'
                    '<title>snap</title><style>html,body{margin:0;padding:0;width:100%%;min-height:100%%;'
                    'background:#e62e5c;}</style></head><body>%s</body></html>' % cards).encode()
            self.send(200, body)
        else:
            self.send(404, page('no'))

class S(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True
S(('127.0.0.1', PORT), H).serve_forever()
