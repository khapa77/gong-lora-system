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
 calls++;return {ok:true,json:async()=>({fw:'TEST',heap:65536,free:32768,course:'<b>Тест</b>',active:8,draft:9,draftName:'Курс Б',cleanup:true,up:90000})}};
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
        assert js('return diagnostics.innerText.includes("Курс Б") && diagnostics.innerText.includes("Очистка") && !diagnostics.innerText.includes("Резервное")')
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
    js("window.fetch=async()=>({json:async()=>({has_course:false,revision:'a0.0'})});return crLoad()")
    js("""window.urls=[]; window.confirm=()=>true;
        window.fetch=async url=>{urls.push(url);return {ok:true,json:async()=>({ok:true,revision:'7.7',days:3,name:'Б',events:1,version:1})}};
        return crPick({files:[new File(['{}'],'new.json')]} )""")
    assert js("return urls.join(',')==='/api/course/validate,/api/course/import?revision=a0.0' && document.getElementById('crPreviewText').textContent.includes('Черновик сохранён')")
    js("window.fetch=async url=>{urls.push(url);return {ok:false,json:async()=>({ok:false,err:'Конфликт'})}};return crApply()")
    assert js("return urls.length===3 && urls[2]==='/api/course/apply?revision=7.7'")
    js("window.fetch=async url=>{urls.push(url);return {json:async()=>({ok:url.endsWith('validate'),err:'Конфликт'})}};return crPick({files:[new File(['{}'],'retry.json')]})")
    assert js("return urls[3]==='/api/course/validate' && urls[4]==='/api/course/import?revision=7.7'")
    print('PASS separate import and stale Apply, no automatic activation')
    js('''window.fetch=async url=>{urls.push(url);return {ok:true,json:async()=>({has_course:true,active_generation:18,length:2})}};return crLoad()''')
    js('return crActivate()')
    assert js("return urls.some(url=>url==='/api/course/activate?i=0&active=18')")
    print('PASS Activate identifies the previously displayed course')
    js("window.fetch=async url=>{urls.push(url);return {ok:false}};return deleteSched(42)")
    assert js("return urls.some(url=>url.includes('/api/day/entry?') && url.includes('&active=18'))")
    js("window.fetch=async()=>({json:async()=>({has_course:true,active_generation:18,length:2,draft_error:true,draft_dirty:true,revision:'8.9'})});return crLoad()")
    assert js("return document.getElementById('crPreview').style.display==='none' && document.getElementById('crStatus').textContent.includes('недоступен')")
    print('PASS day write scoped to ACTIVE and damaged draft isolated')
    js("""window.fetch=async url=>({ok:true,json:async()=>[{id:1,hour:2,min:0,desc:'old-day'}]});
        return applyDays({active:-1,count:5})""")
    assert js("return document.getElementById('schedBody').innerText.includes('old-day')")
    js("window.fetch=url=>new Promise(resolve=>window.releaseOld=resolve);schedNavDay(1)")
    assert js("return !document.querySelector('#schedBody button')")
    js("window.fetch=async url=>({ok:true,json:async()=>[{id:1,hour:3,min:0,desc:'latest-day'}]});schedNavDay(1)")
    js("releaseOld({ok:true,json:async()=>[{id:1,hour:2,min:0,desc:'late'}]})")
    assert js("return document.getElementById('schedBody').innerText.includes('latest-day')")
    print('PASS delayed day response cannot replace the selected day')
    js("window.fetch=url=>new Promise(resolve=>window.releasePreview=resolve);schedNavDay(-1)")
    js("window.fetch=async url=>({ok:true,json:async()=>[{id:1,hour:2,min:0,desc:'course-A'}]});return updateSchedView()")
    assert js("return document.getElementById('schedBody').innerText.includes('course-A')")
    js("window.fetch=async()=>({json:async()=>({has_course:true,active_generation:19,length:2})});return crLoad()")
    assert js("return !document.querySelector('#schedBody button')")
    js("releasePreview({ok:true,json:async()=>[{id:1,hour:2,min:0,desc:'stale'}]})")
    assert js("return !document.querySelector('#schedBody button')")
    print('PASS changing ACTIVE invalidates preview before days refresh')
    js("""HTMLAnchorElement.prototype.click=function(){window.savedName=this.download};
        window.fetch=async()=>({ok:true,blob:async()=>new Blob([JSON.stringify({format:'gong-course',version:1,days:[[]]})])});
        return crExport()""")
    assert js("return window.savedName==='gong-course-v1.json'")
    print('PASS v1 file name')
finally:
    request('', method='DELETE')
