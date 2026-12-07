"""Static and smoke checks for the single-page web UI.

These tests catch the class of regression where a large edit removes a
function that is still referenced by an inline handler or by renderStatus,
which leaves the page half-dead without any server-side error.
"""

import re
import unittest
from pathlib import Path

try:
    import esprima
except ImportError:  # pragma: no cover - CI installs it
    esprima = None

try:
    from py_mini_racer import MiniRacer
except ImportError:  # pragma: no cover - CI installs it
    MiniRacer = None


ROOT = Path(__file__).resolve().parents[2]
HTML = (ROOT / "web" / "index.html").read_text()
SCRIPT = re.search(r"<script>(.*)</script>", HTML, re.S).group(1)

# Names that appear in inline handlers but are not page functions.
JS_BUILTINS = {
    "alert", "confirm", "document", "fetch", "floor", "getElementById",
    "if", "Math", "now", "post",
}

CRITICAL = (
    "renderStatus", "loadPio", "renderPioSwitches", "initPioSwitches",
    "applyLatch", "selectLatch", "toggleLatch", "renderDs18b20",
    "loadDs18b20", "bindHexTips", "syncRes", "saveDs18Row",
    "loadSensors", "renderSensors", "drawSensorChart",
)


def function_names():
    return set(re.findall(
        r"(?:async\s+)?function\s+([A-Za-z_$][\w$]*)\s*\(", SCRIPT))


class UiTest(unittest.TestCase):
    def test_js_syntax(self):
        if esprima is None:
            self.skipTest("esprima not installed")
        esprima.parseScript(SCRIPT)

    def test_inline_handlers_are_defined(self):
        defined = function_names()
        called = set()
        for attr in re.findall(r'on(?:click|change)="([^"]+)"', HTML):
            called |= set(re.findall(r"\b([A-Za-z_$][\w$]*)\s*\(", attr))
        missing = sorted(called - defined - JS_BUILTINS)
        self.assertEqual(missing, [], "undefined inline handlers: %s" % missing)

    def test_element_ids_exist(self):
        ids = set(re.findall(r'id="([^"]+)"', HTML))
        refs = set(re.findall(r"getElementById\('([^']+)'\)", SCRIPT))
        refs |= set(re.findall(r"setText\('([^']+)'", SCRIPT))
        self.assertEqual(sorted(refs - ids), [])

    def test_critical_functions_exist(self):
        defined = function_names()
        missing = [name for name in CRITICAL if name not in defined]
        self.assertEqual(missing, [], "missing UI functions: %s" % missing)

    def test_render_smoke(self):
        if MiniRacer is None:
            self.skipTest("py-mini-racer not installed")
        stubs = r"""
var __els = {};
function __el(id){
  if(!__els[id]){
    __els[id] = {
      id:id, textContent:'', innerHTML:'', checked:false, value:'',
      dataset:{}, style:{}, width:0, height:0, clientWidth:800,
      classList:{add:function(){},remove:function(){},
                 toggle:function(){},contains:function(){return false;}},
      addEventListener:function(){},
      getContext:function(){return {clearRect:function(){},
        setTransform:function(){},beginPath:function(){},moveTo:function(){},
        lineTo:function(){},stroke:function(){},fillText:function(){},
        arc:function(){},fill:function(){}};}
    };
  }
  return __els[id];
}
var document = {getElementById:__el, querySelectorAll:function(){return [];},
                addEventListener:function(){}};
var window = {innerWidth:1024, devicePixelRatio:1,
              addEventListener:function(){}, onerror:null};
var devicePixelRatio = 1;
var console = {log:function(){}, error:function(){}};
function EventSource(){this.onmessage=null;this.onerror=null;}
function fetch(){return {then:function(){return this;},
                         catch:function(){return this;},
                         json:function(){return {then:function(){return this;}};}};}
function setInterval(){return 0;}
function alert(){}
"""
        tail = r"""
renderStatus({version:8,devices:'devices=9 ds18b20=7',
  health:'health=0x00 err_bus=0',err_bus:0,speed:400,rtc:'1',
  host_now:'1',rtc_delta:0,paused:'no',pio_text:'0x5a',pio_raw:'0x5a',
  latches:3,pins:0,health_byte:0,
  temps:[{id:'28-1',mc:25000}]});
renderDs18b20({refreshing:false,ts:1,sensors:[{index:0,rom:'28-00',
  temp_mc:25000,status:0,scratch:{temp_c:25,th:25,tl:15,config:127,
  resolution:12,crc_ok:true,raw:[1,2,3,4,5,6,7,8,9]}}]});
renderPioSwitches(3);
toggleLatch(0,true);
selectLatch(2);
renderSensors({refreshing:false,ts:1,sensors:[{index:0,rom:'28-00',
  temp_mc:25000,status:0,scratch:{temp_c:25,th:25,tl:15,config:127,
  resolution:12,crc_ok:true,raw:[1,2,3,4,5,6,7,8,9]}}]});
'ok';
"""
        ctx = MiniRacer()
        self.assertEqual(ctx.eval(stubs + SCRIPT + tail), "ok")


if __name__ == "__main__":
    unittest.main()
