"""Local Firefox WebDriver; mock only the HTTP transport, never an ESP32."""
import json, pathlib, sys, urllib.request, base64

page = (pathlib.Path(__file__).resolve().parents[1]/'server/web/index.html').read_text()
assert page.index('id="diagnostics"') > page.index('id="sectionWifi"')
root = 'http://127.0.0.1:' + sys.argv[1] + '/session'

def request(path, obj=None, method='POST'):
    data = json.dumps(obj).encode() if obj is not None else None
    req = urllib.request.Request(root + path, data=data, method=method,
                                 headers={'Content-Type': 'application/json'})
    with urllib.request.urlopen(req, timeout=45) as r:
        return json.load(r)['value']

sid = request('', {'capabilities':{'alwaysMatch':{'browserName':'firefox',
                'moz:firefoxOptions':{'args':['-headless']}}}})['sessionId']
root += '/' + sid
mock = """<script>
window.calls=0;window.hiddenTest=false;
Object.defineProperty(document,'hidden',{get:()=>hiddenTest});
window.fetch=async url=>{if (!url.startsWith('/api/diagnostics'))return {ok:false,json:async()=>({})};
 calls++;return {ok:true,json:async()=>({fw:'TEST',heap:65536,free:32768,course:'<b>Тест</b>',up:90000})}};
</script>"""
try:
    request('/url',{'url':'data:text/html;base64,' + base64.b64encode((mock+page).encode()).decode()})
    def js(script):
        return request('/execute/sync', {'script':script,'args':[]})
    assert js('return !diagnostics.open && calls===0')
    js('diagnostics.querySelector("summary").click()')
    for width in [390,1280]:
        request('/window/rect',{'width':width,'height':840})
        js('document.querySelector(".main").style.width="'+str(width)+'px"')
        assert js('return diagnostics.scrollWidth<=diagnostics.clientWidth && diagnostics.innerText.includes("TEST") && diagnostics.innerText.includes("Нет данных") && !diagnostics.querySelector("b") && diagnostics.querySelector("progress").value===50')
        print('PASS layout',js('return document.querySelector(".main").offsetWidth'))
    js('document.getElementById("diagRefresh").click()')
    assert js('return calls===2')
    js('window.hiddenTest=true;document.dispatchEvent(new Event("visibilitychange"))')
    assert js('return diagTimer===null')
    js('window.hiddenTest=false; document.dispatchEvent(new Event("visibilitychange"))')
    assert js('return calls===3 && diagTimer!==null')
    for _ in range(100):
        js('document.getElementById("diagRefresh").click()')
    assert js('return calls===103')
    js('diagnostics.querySelector("summary").click()')
    assert js('return !diagnostics.open && diagTimer===null')
    print('PASS toggle, background, 103 mock requests')
finally:
    request('', method='DELETE')
