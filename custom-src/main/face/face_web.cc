// face_web.cc — локальный веб-интерфейс робота (порт 80):
// вкладка «Глаза» и вкладка «Камера» + REST API.

#include "face_web.h"
#include "face_engine.h"
#include "ip_camera.h"
#include "radio_player.h"
#include "lcd_ui.h"
#include "skill_launcher.h"
#include <application.h>
#include <esp_wifi.h>
#include <esp_event.h>
#include "settings.h"
#include "system_info.h"
#include <esp_lvgl_port.h>
#include "sd_music.h"
#include "local_music.h"
#include "weather.h"
#include <wifi_manager.h>
#include <board.h>
#include "audio_codec.h"
#include "codecs/es8311_audio_codec.h"
#include "mic_tuning.h"
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_http_server.h>
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <time.h>
#include <vector>
#include <utility>

#define TAG "FaceWeb"

namespace {

const char kIndexHtml[] = R"HTML(<!DOCTYPE html>
<html lang="ru"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Xiaozhi · Глаза и Камера</title>
<style>
:root{--bg:#0d1220;--card:#161d2e;--line:#2a3448;--txt:#e8eefc;--mut:#8fa3c8;--acc:#38bcff;--ok:#46d26a}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--txt);font:15px/1.45 -apple-system,"Segoe UI",Roboto,sans-serif}
header{padding:14px 18px;border-bottom:1px solid var(--line);display:flex;gap:14px;align-items:center;flex-wrap:wrap}
header h1{font-size:18px;margin:0}
nav{display:flex;gap:8px;margin-left:auto}
.tab-btn{background:var(--card);border:1px solid var(--line);color:var(--mut);padding:7px 14px;border-radius:20px;cursor:pointer}
.tab-btn.on{color:#fff;border-color:var(--acc);background:#12314a}
main{padding:16px;max-width:1100px;margin:0 auto}
section{display:none}
section.on{display:block}
.card{background:var(--card);border:1px solid var(--line);border-radius:14px;padding:14px;margin-bottom:14px}
h2{font-size:15px;margin:0 0 10px;color:var(--acc)}
.grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(120px,1fr));gap:8px}
button.opt{background:#1b2437;border:1px solid var(--line);color:var(--txt);padding:8px 6px;border-radius:9px;cursor:pointer;font-size:13px}
button.opt.on{border-color:var(--acc);background:#12314a;color:#fff}
.row{display:flex;gap:10px;align-items:center;flex-wrap:wrap;margin:8px 0}
input[type=text]{flex:1;min-width:200px;background:#0f1524;border:1px solid var(--line);color:var(--txt);padding:9px 12px;border-radius:9px;font-size:14px}
button.go{background:var(--acc);border:0;color:#001018;padding:9px 16px;border-radius:9px;font-weight:600;cursor:pointer}
.sw{position:relative;width:44px;height:24px;background:#31405c;border-radius:12px;cursor:pointer}
.sw::after{content:"";position:absolute;top:3px;left:3px;width:18px;height:18px;border-radius:50%;background:#fff;transition:.15s}
.sw.on{background:var(--ok)}
.sw.on::after{left:23px}
label.swl{display:flex;align-items:center;gap:8px;color:var(--mut);cursor:pointer}
.pal{display:flex;gap:8px;flex-wrap:wrap}
.pal .c{width:34px;height:34px;border-radius:50%;border:2px solid #0006;cursor:pointer}
.pal .c.on{border-color:#fff;box-shadow:0 0 0 2px var(--acc)}
#preview{max-width:100%;border-radius:12px;display:block;margin:0 auto;background:#000}
#msg{font-size:13px;color:var(--mut);margin-top:6px;min-height:18px}
</style></head><body>
<header><h1>Xiaozhi · Умные глаза</h1>
<nav>
<button class="tab-btn on" data-t="eyes">Глаза</button>
<button class="tab-btn" data-t="cam">Камера</button>
<button class="tab-btn" data-t="radio">Радио</button>
<button class="tab-btn" data-t="screen">Экран</button>
<button class="tab-btn" data-t="weather">Погода</button>
<button class="tab-btn" data-t="touch">Touch</button>
<button class="tab-btn" data-t="eq">Эквалайзер</button>
<button class="tab-btn" data-t="mic">Микрофон</button>
<button class="tab-btn" data-t="tasks">Задачи</button>
<button class="tab-btn" data-t="set">Настройки</button>
</nav></header>
<main>
<section id="t-eyes" class="on">
  <div class="card"><h2>Эмоции</h2><div class="grid" id="emoGrid"></div></div>
  <div class="card"><h2>Сценки</h2><div class="grid" id="scnGrid"></div></div>
  <div class="card"><h2>Цвет глаз</h2>
    <div class="pal" id="pal"></div>
    <div class="row"><input type="text" id="hexIn" placeholder="#38BCFF" maxlength="7">
    <button class="go" id="hexGo">Задать</button></div>
  </div>
  <div class="card"><h2>Речевой пузырь</h2>
    <div class="row"><input type="text" id="sayIn" placeholder="Привет! Я скучал...">
    <button class="go" id="sayGo">Показать</button></div>
  </div>
</section>
<section id="t-cam">
  <div class="card"><h2>IP-камера</h2>
    <div class="row"><input type="text" id="camUrl" placeholder="http://192.168.1.50/shot.jpg или .../video.mjpeg">
    <button class="go" id="camSave">Сохранить</button>
    <button class="go" id="camSnap">Снять кадр</button></div>
    <img id="preview" alt="нет кадра">
    <div id="msg"></div>
  </div>
</section>
<section id="t-radio">
  <div class="card"><h2>Радио</h2>
    <div class="row"><span id="radioState" style="color:var(--mut)"></span>
    <button class="go" id="radioStop">Стоп</button></div>
    <div id="stationList" style="margin:8px 0"></div>
    <div class="row"><label class="swl" style="min-width:240px">Громкость
      <input type="range" id="volIn" min="0" max="100" value="80" style="flex:1">
      <span id="volVal"></span></label></div>
    <div class="row"><input type="text" id="stName" placeholder="Название станции">
    <input type="text" id="stUrl" placeholder="http://... .mp3">
    <button class="go" id="stAdd">Добавить</button></div>
    <div id="radioMsg" style="font-size:13px;color:var(--mut);margin-top:4px"></div>
  </div>
  <div class="card"><h2>Треки по ссылке</h2>
    <div style="color:var(--mut);font-size:13px;margin-bottom:4px">MP3/AAC по прямой ссылке — их можно
      включать голосом («включи песню <i>Название</i>»). Подойдёт любой HTTP-сервер в вашей сети или
      открытая ссылка в интернете.</div>
    <div id="trackList" style="margin:8px 0"></div>
    <div class="row"><input type="text" id="trName" placeholder="Название (например, Ночь)">
    <input type="text" id="trUrl" placeholder="https://.../song.mp3">
    <button class="go" id="trAdd">Добавить</button></div>
    <div id="trackMsg" style="font-size:13px;color:var(--mut);margin-top:4px"></div>
  </div>
</section>
<section id="t-screen">
  <div class="card"><h2>Громкость и экран</h2>
    <div class="row"><button class="go" id="sysVolDown">−10%</button>
      <span id="sysVolVal" style="min-width:56px;text-align:center">70%</span>
      <button class="go" id="sysVolUp">+10%</button>
      <input type="range" id="sysVolIn" min="0" max="100" step="10" value="70" style="flex:1">
      <span style="color:var(--mut);font-size:13px">общая громкость динамика</span></div>
    <div class="row"><span style="min-width:150px">Яркость экрана</span>
      <input type="range" id="scrBrightIn" min="0" max="100" step="5" value="100" style="flex:1">
      <span id="scrBrightVal" style="min-width:56px;text-align:center">100%</span></div>
    <div class="row"><span style="min-width:150px">Отключение экрана</span>
      <input type="range" id="scrSleepIn" min="0" max="120" step="1" value="0" style="flex:1">
      <span id="scrSleepVal" style="min-width:88px;text-align:center">выключено</span></div>
    <div class="row" style="color:var(--mut);font-size:13px">При отключении показывается заставка «часы и погода» на чёрном фоне. Касание или голосовая команда будят обычный экран. 0 — не отключать.</div>
  </div>
  <div class="card"><h2>Оформление</h2>
    <div class="row" style="color:var(--mut);font-size:13px">Фон страниц:</div>
    <div id="bgBtns" style="display:flex;gap:6px;flex-wrap:wrap;margin:6px 0"></div>
    <div class="row" style="color:var(--mut);font-size:13px;margin-top:6px">Что показывать на первом экране:</div>
    <div class="row"><button class="opt" id="faceEyes">Глаза</button>
      <button class="opt" id="faceWeather">Анимированная погода</button></div>
    <div class="row"><button class="opt" id="wallOn">Заставка (фон-градиент)</button></div>
    <div class="row" style="color:var(--mut);font-size:13px;margin-top:6px">Страницы (что листается свайпом):</div>
    <div class="row" id="pageBtns"></div>
    <div class="row" style="color:var(--mut);font-size:13px;margin-top:6px">Кнопки на экране «Скиллы»:</div>
    <div class="row" id="skillBtns"></div>
    <div class="row"><label class="swl" style="min-width:250px">Позиция глаз
      X <input type="number" id="eyeX" min="0" max="160" style="width:60px">
      Y <input type="number" id="eyeY" min="0" max="86" style="width:60px">
      <button class="go" id="eyeSet">ОК</button>
      <button class="opt" id="eyeCenter">Глаза в центр</button></label></div>
  </div>
</section>
<section id="t-weather">
  <div class="card"><h2>Погода</h2>
    <div class="row"><label class="swl" style="min-width:280px">Город
      <input type="text" id="wCity" placeholder="Краснодар">
      <button class="go" id="wAdd">Добавить</button>
      <button class="opt" id="wOnly" title="Заменить список городов этим одним">Только этот</button></label></div>
    <div class="row" style="color:var(--mut);font-size:13px">Города на экране (показываются по очереди):</div>
    <div id="wCities"></div>
    <div id="wInfo" style="font-size:13px;color:var(--mut);margin:4px 0"></div>
    <div id="wMsg" style="font-size:13px;color:var(--mut);margin:2px 0"></div>
    <div class="row"><button class="opt" id="wthrOn">Карточка погоды на экране глаз</button></div>
  </div>
</section>
<section id="t-touch">
  <div class="card"><h2>Калибровка тача</h2>
    <div class="row" style="color:var(--mut);font-size:13px">Если тап попадает мимо — подвиньте точку касания:</div>
    <div class="row"><label class="swl" style="min-width:280px">Смещение X
      <input type="range" id="calDx" min="-80" max="80" step="1" value="0">
      <span id="calDxv" style="width:40px;display:inline-block;text-align:right">0</span></label></div>
    <div class="row"><label class="swl" style="min-width:280px">Смещение Y
      <input type="range" id="calDy" min="-80" max="80" step="1" value="0">
      <span id="calDyv" style="width:40px;display:inline-block;text-align:right">0</span></label></div>
    <div class="row"><label class="swl"><input type="checkbox" id="calFx"> инвертировать X</label>
      <label class="swl"><input type="checkbox" id="calFy"> инвертировать Y</label></div>
    <div class="row"><button class="go" id="calApply">Применить</button>
      <button class="opt" id="calTest">Тест тача (15 с)</button>
      <button class="opt" id="calReset">Сброс</button>
      <button class="opt" id="calAuto">Автокалибровка</button></div>
    <div id="calMsg" style="font-size:13px;color:var(--mut);margin-top:4px"></div>
  </div>
</section>
<section id="t-eq">
  <div class="card"><h2>Музыка с SD-карты</h2>
    <div id="musicInfo" style="font-size:13px;color:var(--mut);margin-top:4px"></div>
    <div class="row"><button class="go" id="musScan">Пересканировать SD</button></div>
  </div>
  <div class="card"><h2>Эквалайзер музыки</h2>
    <div class="row" style="color:var(--mut);font-size:13px">Влияет на треки с SD-карты:</div>
    <div class="row"><label class="swl" style="min-width:280px">Низ
      <input type="range" id="eq0" min="-12" max="12" step="1" value="0">
      <span id="eq0v" style="width:44px;display:inline-block;text-align:right">0 дБ</span></label></div>
    <div class="row"><label class="swl" style="min-width:280px">Средняя
      <input type="range" id="eq1" min="-12" max="12" step="1" value="0">
      <span id="eq1v" style="width:44px;display:inline-block;text-align:right">0 дБ</span></label></div>
    <div class="row"><label class="swl" style="min-width:280px">Верх
      <input type="range" id="eq2" min="-12" max="12" step="1" value="0">
      <span id="eq2v" style="width:44px;display:inline-block;text-align:right">0 дБ</span></label></div>
    <div class="row"><button class="go" id="eqSet">Применить</button>
      <button class="go" id="eqReset" style="margin-left:8px">Сброс</button></div>
  </div>
</section>
<section id="t-mic">
  <div class="card"><h2>Микрофон (ES8311 + AFE)</h2>
    <div class="row"><span style="min-width:190px">PGA ES8311 (аналог. усиление)</span>
      <select id="micPga">
        <option value="0">0 дБ</option><option value="6">6 дБ</option><option value="12">12 дБ</option>
        <option value="18">18 дБ</option><option value="24">24 дБ</option><option value="30">30 дБ</option>
        <option value="36">36 дБ</option><option value="42">42 дБ</option>
      </select></div>
    <div class="row"><span style="min-width:190px">Цифровой буст ADC</span>
      <select id="micBoost">
        <option value="0">0 дБ</option><option value="6">+6 дБ</option><option value="12">+12 дБ</option>
      </select></div>
    <div class="row"><label class="swl"><div class="sw on" id="micAgc"></div>AGC (автоусиление AFE)</label></div>
    <div class="row"><span style="min-width:190px">Режим AGC</span>
      <select id="micAgcMode">
        <option value="0">WebRTC</option><option value="1">WakeNet</option>
      </select></div>
    <div class="row"><label class="swl" style="min-width:280px">Целевой уровень AGC
      <input type="range" id="micTarget" min="0" max="20" step="1" value="3" style="flex:1">
      <span id="micTargetv" style="width:64px;display:inline-block;text-align:right">-3 дБFS</span></label></div>
    <div class="row"><label class="swl" style="min-width:280px">Сжатие AGC
      <input type="range" id="micGain" min="0" max="30" step="1" value="12" style="flex:1">
      <span id="micGainv" style="width:64px;display:inline-block;text-align:right">12 дБ</span></label></div>
    <div class="row"><button class="go" id="micApply">Применить</button>
      <button class="opt" id="micReset">Сброс</button></div>
    <div style="color:var(--mut);font-size:13px;margin-top:4px">PGA и буст применяются сразу (сохраняются в NVS); смена AGC пересоздаёт AFE на лету. Повышайте усиление, пока raw rms не станет около -35…-25 дБ, а clip — 0%.</div>
    <div id="micMsg" style="font-size:13px;color:var(--mut);margin-top:4px"></div>
  </div>
  <div class="card"><h2>Тест микрофона</h2>
    <div class="row"><button class="go" id="micTestStart">Начать тест</button>
      <button class="opt" id="micTestStop" style="margin-left:8px">Остановить тест</button>
      <span id="micTestState" style="font-size:13px;color:var(--mut);margin-left:8px">тест остановлен</span></div>
    <div id="micMetrics" style="font-size:13px;color:var(--mut);margin-top:4px">Метрик пока нет.</div>
    <div style="color:var(--mut);font-size:13px;margin-top:4px">Во время теста метрики обновляются каждые ~2 с и дублируются в лог устройства. «Остановить тест» прекращает сбор метрик и вывод в лог. raw — до AFE, afe — после обработки.</div>
  </div>
</section>
<section id="t-tasks">
  <div class="card"><h2>Задачи и напоминания</h2>
    <div class="row"><input type="text" id="tkTitle" placeholder="Купить хлеб">
      <input type="datetime-local" id="tkRemind" style="background:#0f1524;border:1px solid var(--line);color:var(--txt);padding:8px 10px;border-radius:9px">
      <select id="tkRepeat" style="background:#0f1524;border:1px solid var(--line);color:var(--txt);padding:8px 10px;border-radius:9px">
        <option value="">без повтора</option>
        <option value="daily">каждый день</option>
        <option value="weekdays">по будням</option>
        <option value="weekly">каждую неделю</option>
        <option value="monthly">каждый месяц</option>
      </select>
      <button class="go" id="tkAdd">Добавить</button></div>
    <div style="color:var(--mut);font-size:13px;margin:2px 0 6px">Время — для напоминания (необязательно). Голосом: «напомни завтра в 18:00 позвонить маме», «напоминай каждый день в 8:30 принять таблетку».</div>
    <div id="tkList"></div>
    <div id="tkMsg" style="font-size:13px;color:var(--mut);margin-top:4px"></div>
  </div>
  <div class="card"><h2>Подключение к серверу</h2>
    <div style="color:var(--mut);font-size:13px;margin-bottom:4px">Устройство, настроенное на сервере, работает без токена. Токен нужен только для посторонних клиентов (берётся в /admin → «Задачи»). URL можно оставить пустым — берётся адрес сервера из настроек сети (порт 8003).</div>
    <div class="row"><input type="text" id="tkUrl" placeholder="http://192.168.1.10:8003 (пусто — авто)">
    <input type="text" id="tkToken" placeholder="токен (необязательно)"></div>
    <div class="row"><button class="go" id="tkSave">Сохранить</button></div>
  </div>
</section>
<section id="t-set">
  <div class="card"><h2>Режимы</h2>
    <label class="swl"><div class="sw on" id="swEnabled"></div>Движок глаз включён</label>
    <label class="swl"><div class="sw on" id="swIdle"></div>Случайные эмоции и сценки в простое</label>
    <label class="swl"><div class="sw on" id="swNight"></div>Приглушение подсветки ночью (22:00–7:00)</label>
  </div>
  <div class="card"><h2>Статус</h2><div id="status" style="color:var(--mut)"></div></div>
</section>
</main>
<script>
const COLORS=[["auto","авто"],["#38BCFF","голубой"],["#0048FF","синий"],["#46D26A","зелёный"],
["#FF8FA3","розовый"],["#FF3838","красный"],["#FFD23F","золотой"],["#B388FF","фиолетовый"],["#FFFFFF","белый"],["#FF9F1C","оранжевый"]];
let st={};
function j(u,o){return fetch(u,o).then(r=>r.json()).catch(e=>({error:String(e)}))}
async function load(){
  st=await j('/api/status');
  render();
}
function render(){
  document.getElementById('status').textContent=
   `Эмоция: ${st.emotion||'-'} · Сценка: ${st.scene||'-'} · Цвет: ${st.color_name||'-'} · Uptime: ${Math.round((st.uptime||0)/60)} мин`;
  sw('swEnabled',st.enabled); sw('swIdle',st.idle_cycle); sw('swNight',st.night_dimming);
  document.getElementById('camUrl').value=st.camera_url||'';
}
function sw(id,on){const e=document.getElementById(id);e.classList.toggle('on',!!on);}
async function buildLists(){
  const l=await j('/api/eyes/list');
  const eg=document.getElementById('emoGrid'); eg.innerHTML='';
  l.emotions.forEach(n=>{const b=document.createElement('button');b.className='opt';b.textContent=n;
    b.onclick=()=>{j('/api/eyes/emotion',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({name:n})}).then(()=>{mark(eg,b)});};eg.appendChild(b);});
  const sg=document.getElementById('scnGrid'); sg.innerHTML='';
  l.scenes.forEach(n=>{const b=document.createElement('button');b.className='opt';b.textContent=n;
    b.onclick=()=>{j('/api/eyes/scene',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({name:n})}).then(()=>{mark(sg,b)});};sg.appendChild(b);});
  const pal=document.getElementById('pal'); pal.innerHTML='';
  COLORS.forEach(([v,t])=>{const d=document.createElement('div');d.className='c';d.title=t;
    if(v!=='auto')d.style.background=v;else{d.style.background='linear-gradient(135deg,#38bcff,#ff9f1c)';}
    d.onclick=()=>{j('/api/eyes/color',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({hex:v})}).then(()=>{[...pal.children].forEach(x=>x.classList.remove('on'));d.classList.add('on');load()});};
    pal.appendChild(d);});
}
function mark(grid,btn){[...grid.children].forEach(x=>x.classList.remove('on'));btn.classList.add('on');}
function buildRadio(){
  buildTracks();
  j('/api/radio').then(r=>{
    const list=document.getElementById('stationList'); if(!list) return;
    list.innerHTML='';
    (r.stations||[]).forEach((s,i)=>{
      const row=document.createElement('div'); row.className='row'; row.style.margin='4px 0';
      const b=document.createElement('button'); b.className='opt'; b.style.flex='1'; b.textContent=s.name;
      b.onclick=()=>j('/api/radio/play',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({index:i})}).then(()=>buildRadio());
      const d=document.createElement('button'); d.className='opt'; d.textContent='✕'; d.style.width='46px';
      d.onclick=()=>j('/api/radio/del',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({index:i})}).then(()=>buildRadio());
      if(r.playing&&r.current_index===i)b.classList.add('on');
      row.appendChild(b); row.appendChild(d); list.appendChild(row);
    });
    document.getElementById('radioState').textContent=r.playing?('Играет: '+r.current):'Остановлено';
    document.getElementById('volIn').value=r.volume||80;
    document.getElementById('volVal').textContent=(r.volume||80)+'%';
  });
}
document.getElementById('radioStop').onclick=()=>j('/api/radio/stop',{method:'POST'}).then(buildRadio);
document.getElementById('volIn').oninput=()=>{document.getElementById('volVal').textContent=document.getElementById('volIn').value+'%'};
document.getElementById('volIn').onchange=()=>j('/api/radio/volume',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({value:parseInt(document.getElementById('volIn').value,10)})}).then(buildRadio);
function buildTracks(){
  j('/api/tracks').then(r=>{
    const list=document.getElementById('trackList'); if(!list) return;
    list.innerHTML='';
    (r.tracks||[]).forEach((t,i)=>{
      const row=document.createElement('div'); row.className='row'; row.style.margin='4px 0';
      const b=document.createElement('button'); b.className='opt'; b.style.flex='1'; b.textContent=t.name;
      b.onclick=()=>j('/api/tracks/play',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({index:i})}).then(buildRadio);
      const d=document.createElement('button'); d.className='opt'; d.textContent='✕'; d.style.width='46px';
      d.onclick=()=>j('/api/tracks/del',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({index:i})}).then(buildRadio);
      if(r.playing_oneshot)b.classList.add('on');
      row.appendChild(b); row.appendChild(d); list.appendChild(row);
    });
  });
}
document.getElementById('trAdd').onclick=()=>{
  const name=document.getElementById('trName').value.trim(), url=document.getElementById('trUrl').value.trim();
  j('/api/tracks/add',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({name,url})})
   .then(r=>{document.getElementById('trackMsg').textContent=r.error?('Ошибка: '+r.error):'Трек добавлен';
     if(!r.error){document.getElementById('trName').value='';document.getElementById('trUrl').value='';}
     buildRadio();});
};
document.getElementById('faceEyes').onclick=()=>j('/api/ui/face',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({suppressed:false})}).then(load);
document.getElementById('faceWeather').onclick=()=>j('/api/ui/face',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({suppressed:true})}).then(load);
document.getElementById('wallOn').onclick=()=>postJson('/api/ui/wall',{on:!document.getElementById('wallOn').classList.contains('on')}).then(buildScreen);
document.getElementById('wthrOn').onclick=()=>postJson('/api/ui/weather',{on:!document.getElementById('wthrOn').classList.contains('on')}).then(buildScreen);
document.getElementById('sysVolDown').onclick=()=>sysVolStep(-10);
document.getElementById('sysVolUp').onclick=()=>sysVolStep(10);
document.getElementById('sysVolIn').onchange=()=>sysVol(parseInt(document.getElementById('sysVolIn').value,10));
document.getElementById('scrBrightIn').onchange=()=>scrBright(parseInt(document.getElementById('scrBrightIn').value,10));
document.getElementById('scrSleepIn').oninput=()=>{
  const v=parseInt(document.getElementById('scrSleepIn').value,10);
  document.getElementById('scrSleepVal').textContent=(v>0?(v+' мин'):'выключено');
};
document.getElementById('scrSleepIn').onchange=()=>scrSleep(parseInt(document.getElementById('scrSleepIn').value,10));
document.getElementById('calDx').oninput=()=>{document.getElementById('calDxv').textContent=document.getElementById('calDx').value};
document.getElementById('calDy').oninput=()=>{document.getElementById('calDyv').textContent=document.getElementById('calDy').value};
document.getElementById('calApply').onclick=()=>{
  j('/api/ui/touch',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({
    dx:parseInt(document.getElementById('calDx').value,10),
    dy:parseInt(document.getElementById('calDy').value,10),
    flipx:document.getElementById('calFx').checked,
    flipy:document.getElementById('calFy').checked})})
   .then(()=>{document.getElementById('calMsg').textContent='Сохранено';document.getElementById('calTest').click();});};
document.getElementById('calAuto').onclick=()=>j('/api/ui/touch_auto',{method:'POST'}).then(()=>{document.getElementById('calMsg').textContent='Коснитесь красного перекрестия в центре экрана';});
document.getElementById('calReset').onclick=()=>{
  j('/api/ui/touch',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({dx:0,dy:0,flipx:false,flipy:false})})
   .then(()=>{document.getElementById('calMsg').textContent='Сброшено';load();});};
document.getElementById('calTest').onclick=()=>j('/api/ui/touch_test',{method:'POST'});
document.getElementById('stAdd').onclick=()=>{
  const name=document.getElementById('stName').value.trim(), url=document.getElementById('stUrl').value.trim();
  j('/api/radio/add',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({name,url})})
   .then(r=>{document.getElementById('radioMsg').textContent=r.error?('Ошибка: '+r.error):'Станция добавлена';
     if(!r.error){document.getElementById('stName').value='';document.getElementById('stUrl').value='';}
     buildRadio();});
};
function tkFmt(ts){
  if(!ts) return '';
  const d=new Date(ts*1000);
  return d.toLocaleDateString('ru-RU',{day:'numeric',month:'short'})+' '+
    d.toLocaleTimeString('ru-RU',{hour:'2-digit',minute:'2-digit'});
}
function tkMsg(t){const el=document.getElementById('tkMsg');if(el)el.textContent=t||'';}
async function buildTasks(){
  const c=await j('/api/tasks/config');
  if(!c.error){
    document.getElementById('tkUrl').value=c.url||'';
    document.getElementById('tkToken').value=c.token||'';
  }
  const r=await j('/api/tasks');
  const box=document.getElementById('tkList'); box.innerHTML='';
  if(r.error){tkMsg('Ошибка: '+r.error);return;}
  tkMsg('');
  const tasks=(r.tasks||[]).filter(t=>!t.done);
  if(!tasks.length){
    box.innerHTML='<div style="color:var(--mut);font-size:13px">Активных задач нет.</div>';
    return;
  }
  const repLabels={daily:'каждый день',weekdays:'по будням',weekly:'каждую неделю',monthly:'каждый месяц'};
  tasks.forEach(t=>{
    const row=document.createElement('div');
    row.style.cssText='display:flex;gap:8px;align-items:center;padding:8px 0;border-top:1px solid var(--line)';
    const ck=document.createElement('button'); ck.className='opt'; ck.textContent='\u2713'; ck.title='Выполнено';
    ck.onclick=()=>postJson('/api/tasks',{action:'done',id:t.id,done:true}).then(()=>buildTasks());
    const txt=document.createElement('div'); txt.style.cssText='flex:1';
    const when=tkFmt(t.remind_at||t.due);
    const rep=repLabels[t.repeat]?(' · '+repLabels[t.repeat]):'';
    txt.textContent=t.title+(when?(' — '+when):'')+rep;
    const del=document.createElement('button'); del.className='opt'; del.textContent='\u2715';
    del.onclick=()=>{if(confirm('Удалить задачу?'))postJson('/api/tasks',{action:'delete',id:t.id}).then(()=>buildTasks());};
    row.appendChild(ck); row.appendChild(txt); row.appendChild(del); box.appendChild(row);
  });
}
document.getElementById('tkAdd').onclick=()=>{
  const title=document.getElementById('tkTitle').value.trim();
  if(!title){tkMsg('Введите название задачи');return;}
  const rv=document.getElementById('tkRemind').value;
  const ts=rv?Math.floor(new Date(rv).getTime()/1000):null;
  const repEl=document.getElementById('tkRepeat');
  const rep=repEl?repEl.value:'';
  const body={action:'add',title};
  if(rep)body.repeat=rep;
  if(ts&&!isNaN(ts)){body.remind_at=ts;body.due=ts;}
  postJson('/api/tasks',body).then(r=>{
    if(r&&r.error){tkMsg('Ошибка: '+r.error);return;}
    document.getElementById('tkTitle').value='';document.getElementById('tkRemind').value='';
    if(repEl)repEl.value='';
    buildTasks();
  });
};
document.getElementById('tkSave').onclick=()=>{
  postJson('/api/tasks/config',{url:document.getElementById('tkUrl').value.trim(),token:document.getElementById('tkToken').value.trim()})
    .then(r=>{tkMsg(r&&r.error?('Ошибка: '+r.error):'Сохранено');buildTasks();});
};
document.querySelectorAll('.tab-btn').forEach(b=>b.onclick=()=>{
  // Уход с вкладки «Микрофон» останавливает тест — лог не засоряется.
  if(micTestOn && b.dataset.t!=='mic')micTestSet(false);
  document.querySelectorAll('.tab-btn').forEach(x=>x.classList.remove('on'));b.classList.add('on');
  document.querySelectorAll('section').forEach(s=>s.classList.remove('on'));
  document.getElementById('t-'+b.dataset.t).classList.add('on');
  if(b.dataset.t==='mic')buildMic();
  if(b.dataset.t==='tasks')buildTasks();});
document.getElementById('hexGo').onclick=()=>{
  const hex=document.getElementById('hexIn').value.trim();
  j('/api/eyes/color',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({hex})}).then(load)};
document.getElementById('sayGo').onclick=()=>{
  const text=document.getElementById('sayIn').value;
  if(text)j('/api/eyes/say',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({text})})};
document.getElementById('camSave').onclick=()=>{
  const url=document.getElementById('camUrl').value.trim();
  j('/api/camera/config',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({url})})
   .then(r=>{document.getElementById('msg').textContent=r.error?('Ошибка: '+r.error):'URL сохранён';load()})};
document.getElementById('camSnap').onclick=()=>{
  document.getElementById('preview').src='/api/camera/frame?'+Date.now();
  document.getElementById('msg').textContent='Снимаю кадр...'};
[['swEnabled','/api/eyes/enabled'],['swIdle','/api/eyes/idle_cycle'],['swNight','/api/eyes/night_dim']]
 .forEach(([id,api])=>{document.getElementById(id).onclick=()=>{
   const on=!document.getElementById(id).classList.contains('on');
   j(api,{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({value:on})}).then(load)}});

const PAGE_NAMES=['Глаза','Радио','Музыка','Скиллы'];
const SKILL_NAMES=['Волна','Музыка','Сказки','Погода','Новости','Стоп'];
function postJson(u,b){return j(u,{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(b)})}
function sysVol(v){postJson('/api/volume',{value:v}).then(sysVolReload)}
function sysVolStep(d){postJson('/api/volume',{delta:d}).then(sysVolReload)}
function sysVolShow(v){if(v==null)v=70;document.getElementById('sysVolVal').textContent=v+'%';document.getElementById('sysVolIn').value=v}
function sysVolReload(r){if(r&&r.error)return;sysVolShow(r&&r.value!=null?r.value:st_vol_cache)}
let st_vol_cache=70;
function scrBright(v){postJson('/api/brightness',{value:v}).then(scrBrightReload)}
function scrBrightShow(v){if(v==null)v=100;document.getElementById('scrBrightVal').textContent=v+'%';document.getElementById('scrBrightIn').value=v}
function scrBrightReload(r){if(r&&r.error)return;scrBrightShow(r&&r.value!=null?r.value:st_bright_cache)}
let st_bright_cache=100;
function scrSleepShow(v){
  if(v==null)v=0;
  document.getElementById('scrSleepIn').value=v;
  document.getElementById('scrSleepVal').textContent=(v>0?(v+' мин'):'выключено');
}
function scrSleep(v){postJson('/api/ui/sleep',{minutes:v}).then(scrSleepReload)}
function scrSleepReload(r){if(r&&r.error)return;if(r&&r.minutes!=null)scrSleepShow(r.minutes)}
function applyScreenCfg(r){
  st_vol_cache=(r.volume==null)?70:r.volume; sysVolShow(st_vol_cache);
  st_bright_cache=(r.brightness==null)?100:r.brightness; scrBrightShow(st_bright_cache);
  scrSleepShow(r.sleep_min==null?0:r.sleep_min);
  document.getElementById('wallOn').classList.toggle('on',r.wall_on!==false);
  document.getElementById('wthrOn').classList.toggle('on',r.weather_on!==false);
  const pb=document.getElementById('pageBtns');
  if(pb.children.length===0){
    PAGE_NAMES.forEach((n,i)=>{const b=document.createElement('button');b.className='opt';b.textContent=n;
      b.onclick=()=>postJson('/api/ui/page',{index:i,on:!b.classList.contains('on')}).then(buildScreen);
      pb.appendChild(b);});
  }
  (r.pages||[1,1,1,1]).forEach((v,i)=>{const b=pb.children[i];if(b)b.classList.toggle('on',!!v)});
  const sb=document.getElementById('skillBtns');
  if(sb.children.length===0){
    SKILL_NAMES.forEach((n,i)=>{const b=document.createElement('button');b.className='opt';b.textContent=n;
      b.onclick=()=>postJson('/api/ui/skill',{index:i,on:!b.classList.contains('on')}).then(buildScreen);
      sb.appendChild(b);});
  }
  (r.skills||[]).forEach((v,i)=>{const b=sb.children[i];if(b)b.classList.toggle('on',!!v)});
}
function wMsg(rr){
  const el=document.getElementById('wMsg'); if(!el) return;
  el.textContent=!rr?'':(rr.error?('Ошибка: '+rr.error):
    (rr.ok?'Сохранено, данные подтянутся через несколько секунд':''));
}
function renderCities(r){
  const box=document.getElementById('wCities'); if(!box) return;
  box.innerHTML='';
  const list=(r.cities&&r.cities.length)?r.cities:(r.city?[r.city]:[]);
  const ok=r.cities_ok||[];
  list.forEach((n,i)=>{
    const row=document.createElement('div'); row.className='row'; row.style.margin='4px 0';
    const b=document.createElement('button'); b.className='opt'; b.style.flex='1';
    b.textContent=(i===r.city_index?'\u25B6 ':'')+n+(ok[i]?'':' (нет данных)');
    b.onclick=()=>postJson('/api/ui/city/current',{index:i}).then(buildScreen);
    if(i===r.city_index)b.classList.add('on');
    const d=document.createElement('button'); d.className='opt'; d.textContent='\u2715'; d.style.width='46px';
    d.onclick=()=>postJson('/api/ui/city/del',{index:i}).then(rr=>{wMsg(rr);buildScreen();});
    row.appendChild(b); row.appendChild(d); box.appendChild(row);
  });
}
function buildScreen(){
  j('/api/ui/status').then(r=>{
    applyScreenCfg(r);
    if(r.touch){
      document.getElementById('calDx').value=r.touch.dx||0;
      document.getElementById('calDy').value=r.touch.dy||0;
      document.getElementById('calDxv').textContent=r.touch.dx||0;
      document.getElementById('calDyv').textContent=r.touch.dy||0;
      document.getElementById('calFx').checked=!!r.touch.flipx;
      document.getElementById('calFy').checked=!!r.touch.flipy;
    }
    if(r.eyes){
      document.getElementById('faceEyes').classList.toggle('on',!r.eyes.suppressed);
      document.getElementById('faceWeather').classList.toggle('on',!!r.eyes.suppressed);
    }
    const wx=r.weather||{};
    const shown=(r.cities&&r.cities.length&&r.cities[r.city_index])?r.cities[r.city_index]:(r.city||'');
    document.getElementById('wInfo').textContent =
      wx.valid ? (shown+': '+(wx.temp>0?'+':'')+Math.round(wx.temp)+'\u00B0, '+wx.desc+
        ' (мин '+Math.round(wx.tmin)+'\u00B0 / макс '+Math.round(wx.tmax)+'\u00B0)')
               : (shown?('Погода по «'+shown+'» ещё не загружена'):'Погода ещё не загружена');
    renderCities(r);
    const bgs=document.getElementById('bgBtns');
    if(bgs.children.length===0){
      const names=['Синий','Космос','Фиолет','Изумруд','Закат','Графит','Океан','Рассвет'];
      names.forEach((n,i)=>{
        const b=document.createElement('button'); b.className='opt'; b.textContent=n;
        b.style.width='auto'; b.style.padding='4px 10px';
        if(r.bg===i)b.classList.add('on');
        b.onclick=()=>j('/api/ui/bg',{method:'POST',headers:{'Content-Type':'application/json'},
          body:JSON.stringify({preset:i})}).then(buildScreen);
        bgs.appendChild(b);
      });
    }
    document.getElementById('eyeX').value=r.eyes?r.eyes.x:80;
    document.getElementById('eyeY').value=r.eyes?r.eyes.y:4;
    const mu=r.music||{};
    document.getElementById('musicInfo').textContent = mu.mounted?
      ('SD: смонтирована, треков: '+mu.count+(mu.playing?(' играет «'+mu.title+'»'):'')) :
      'SD-карта не обнаружена';
    const eq=mu.eq||[0,0,0];
    for(let i=0;i<3;i++){
      document.getElementById('eq'+i).value=eq[i];
      document.getElementById('eq'+i+'v').textContent=eq[i]+' дБ';
    }
  });
}
document.getElementById('wAdd').onclick=()=>{
  const c=document.getElementById('wCity').value.trim();
  if(!c){return;}
  postJson('/api/ui/city/add',{city:c}).then(r=>{
    if(r&&r.ok)document.getElementById('wCity').value='';
    wMsg(r); buildScreen();});
};
document.getElementById('wOnly').onclick=()=>{
  const c=document.getElementById('wCity').value.trim();
  if(!c){return;}
  postJson('/api/ui/city',{city:c}).then(r=>{
    if(r&&r.ok)document.getElementById('wCity').value='';
    wMsg(r); buildScreen();});
};
document.getElementById('eyeCenter').onclick=()=>{
  j('/api/ui/eyes',{method:'POST',headers:{'Content-Type':'application/json'},
    body:JSON.stringify({x:-1,y:-1})}).then(buildScreen);
};
document.getElementById('eyeSet').onclick=()=>{
  j('/api/ui/eyes',{method:'POST',headers:{'Content-Type':'application/json'},
    body:JSON.stringify({x:parseInt(document.getElementById('eyeX').value,10),
      y:parseInt(document.getElementById('eyeY').value,10)})}).then(buildScreen);
};
document.getElementById('musScan').onclick=()=>j('/api/music/scan',{method:'POST'}).then(buildScreen);
for(let i=0;i<3;i++){
  document.getElementById('eq'+i).oninput=(ev)=>{
    document.getElementById('eq'+i+'v').textContent=ev.target.value+' дБ';
  };
}
document.getElementById('eqSet').onclick=()=>{
  j('/api/music/eq',{method:'POST',headers:{'Content-Type':'application/json'},
    body:JSON.stringify({low:parseInt(document.getElementById('eq0').value,10),
      mid:parseInt(document.getElementById('eq1').value,10),
      high:parseInt(document.getElementById('eq2').value,10)})}).then(buildScreen);
};
document.getElementById('eqReset').onclick=()=>{
  j('/api/music/eq',{method:'POST',headers:{'Content-Type':'application/json'},
    body:JSON.stringify({low:0,mid:0,high:0})}).then(buildScreen);
};

function micShow(c){
  if(!c||c.error)return;
  document.getElementById('micPga').value=c.pga_db;
  document.getElementById('micBoost').value=c.boost_db;
  document.getElementById('micAgc').classList.toggle('on',!!c.agc);
  document.getElementById('micAgcMode').value=c.agc_mode;
  document.getElementById('micTarget').value=c.agc_target_dbfs;
  document.getElementById('micTargetv').textContent='-'+c.agc_target_dbfs+' дБFS';
  document.getElementById('micGain').value=c.agc_gain_db;
  document.getElementById('micGainv').textContent=c.agc_gain_db+' дБ';
}
function micMetricsShow(m){
  const e=document.getElementById('micMetrics');
  if(!m||!m.updated_ms){e.textContent='Метрик пока нет — нажмите «Начать тест».';return;}
  const vad=(m.vad===1?'речь':(m.vad===0?'тишина':'нет данных'));
  e.textContent='raw: peak '+m.raw_peak_db.toFixed(1)+' дБ, rms '+m.raw_rms_db.toFixed(1)+' дБ, clip '+m.raw_clip_pct.toFixed(2)+'% · '+
    'AFE: peak '+m.afe_peak_db.toFixed(1)+' дБ, rms '+m.afe_rms_db.toFixed(1)+' дБ, clip '+m.afe_clip_pct.toFixed(2)+'% · VAD: '+vad;
}
let micTestOn=false;
function micTestShow(on){
  micTestOn=!!on;
  document.getElementById('micTestState').textContent=micTestOn?'тест идёт':'тест остановлен';
}
function micTestSet(on){
  return postJson('/api/mic/test',{enabled:!!on}).then(r=>{
    if(r&&!r.error){micTestShow(r.test);micMetricsShow(r.metrics);}
  });
}
document.getElementById('micTestStart').onclick=()=>micTestSet(true);
document.getElementById('micTestStop').onclick=()=>micTestSet(false);
function buildMic(){j('/api/mic').then(c=>{if(!c||c.error)return;micShow(c);micTestShow(c.test);micMetricsShow(c.metrics);});}
document.getElementById('micTarget').oninput=()=>{document.getElementById('micTargetv').textContent='-'+document.getElementById('micTarget').value+' дБFS';};
document.getElementById('micGain').oninput=()=>{document.getElementById('micGainv').textContent=document.getElementById('micGain').value+' дБ';};
document.getElementById('micAgc').onclick=()=>document.getElementById('micAgc').classList.toggle('on');
function micForm(){
  return {pga_db:parseInt(document.getElementById('micPga').value,10),
    boost_db:parseInt(document.getElementById('micBoost').value,10),
    agc:document.getElementById('micAgc').classList.contains('on'),
    agc_mode:parseInt(document.getElementById('micAgcMode').value,10),
    agc_gain_db:parseInt(document.getElementById('micGain').value,10),
    agc_target_dbfs:parseInt(document.getElementById('micTarget').value,10)};
}
document.getElementById('micApply').onclick=()=>{
  postJson('/api/mic',micForm()).then(r=>{
    micShow(r);micMetricsShow(r.metrics);
    document.getElementById('micMsg').textContent=r.error?('Ошибка: '+r.error):'Применено и сохранено';
  });
};
document.getElementById('micReset').onclick=()=>{
  postJson('/api/mic',{pga_db:30,boost_db:12,agc:true,agc_mode:0,agc_gain_db:12,agc_target_dbfs:3}).then(r=>{
    micShow(r);micMetricsShow(r.metrics);
    document.getElementById('micMsg').textContent=r.error?('Ошибка: '+r.error):'Сброшено на значения по умолчанию';
  });
};
setInterval(()=>{
  const sec=document.getElementById('t-mic');
  if(!sec||!sec.classList.contains('on')||!micTestOn)return;
  j('/api/mic').then(c=>{if(c&&!c.error)micMetricsShow(c.metrics);});
},1500);
load();buildLists();buildRadio();buildScreen();buildMic();
</script></body></html>)HTML";

// Запятая добавляется только если есть дополнительные поля. Раньше она
// ставилась всегда, и без полей получалось {"ok":true,} — JS JSON.parse падал
// с «Expected double-quoted property name in JSON at position 11», а кнопки
// веба показывали «Ошибка: SyntaxError...».
std::string JsonOk(const char* extra = "") {
    std::string s = "{\"ok\":true";
    if (extra != nullptr && extra[0] != '\0') {
        s += ',';
        s += extra;
    }
    s += '}';
    return s;
}

// JSON-строка в кавычках: название города или трека с кавычкой либо обратным
// слэзом ломало разбор всего ответа на стороне браузера
std::string JsonStr(const std::string& v) {
    std::string out;
    out.reserve(v.size() + 8);
    out += '"';
    for (unsigned char c : v) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += (char)c;
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c == '\t') {
            out += "\\t";
        } else if (c < 0x20) {
            char b[8];
            snprintf(b, sizeof(b), "\\u%04X", c);
            out += b;
        } else {
            out += (char)c;
        }
    }
    out += '"';
    return out;
}

std::string JsonErr(const std::string& msg) {
    std::string s = "{\"ok\":false,\"error\":";
    s += JsonStr(msg);
    s += '}';
    return s;
}

esp_err_t SendJson(httpd_req_t* req, const std::string& body) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, body.c_str(), body.size());
    return ESP_OK;
}

bool ParseBody(httpd_req_t* req, char* buf, size_t buf_size, cJSON** out) {
    int len = req->content_len;
    if (len <= 0 || (size_t)len >= buf_size) return false;
    if (httpd_req_recv(req, buf, len) != len) return false;
    buf[len] = 0;
    *out = cJSON_Parse(buf);
    return *out != nullptr;
}

FaceEngine& face() { return FaceEngine::GetInstance(); }

esp_err_t ApiStatus(httpd_req_t* req) {
    auto& cam = IpCamera::GetInstance();
    // emotion/scene/camera_url — свободный текст из POST веба (url камеры до
    // 500 символов): кавычка или слэш ломали разбор ответа браузером, поэтому
    // строки экранируем. Буфер в куче (тот же приём, что /api/ui/status): после
    // экранирования url вдвое длиннее, а кадр таска httpd маленький.
    std::string emo_js = JsonStr(face().CurrentEmotion());
    std::string scene_js = JsonStr(face().CurrentScene());
    std::string color_js = JsonStr(face().EyeColorName());
    std::string url_js = JsonStr(cam.GetUrl());
    std::string out(1536, '\0');
    int n = snprintf(&out[0], out.size(),
        "{\"enabled\":%s,\"idle_cycle\":%s,\"night_dimming\":%s,"
        "\"emotion\":%s,\"scene\":%s,\"color_name\":%s,"
        "\"camera_url\":%s,\"uptime\":%u}",
        face().IsEnabled() ? "true" : "false",
        face().IsIdleCycle() ? "true" : "false",
        face().IsNightDimming() ? "true" : "false",
        emo_js.c_str(), scene_js.c_str(), color_js.c_str(), url_js.c_str(),
        (unsigned)(esp_timer_get_time() / 1000000));
    if (n < 0) n = 0; else if ((size_t)n >= out.size()) n = (int)out.size() - 1;
    out.resize((size_t)n);
    return SendJson(req, out);
}

esp_err_t ApiEyesList(httpd_req_t* req) {
    cJSON* root = cJSON_CreateObject();
    cJSON* em = cJSON_AddArrayToObject(root, "emotions");
    for (auto& n : face().GetEmotionNames()) cJSON_AddItemToArray(em, cJSON_CreateString(n.c_str()));
    cJSON* sc = cJSON_AddArrayToObject(root, "scenes");
    for (auto& n : face().GetSceneNames()) cJSON_AddItemToArray(sc, cJSON_CreateString(n.c_str()));
    char* s = cJSON_PrintUnformatted(root);
    std::string body = s ? s : "{}";
    if (s) free(s);
    cJSON_Delete(root);
    return SendJson(req, body);
}

esp_err_t ApiSimple(httpd_req_t* req, const char* key, void (*apply)(const char* value)) {
    char buf[512];
    cJSON* root;
    if (!ParseBody(req, buf, sizeof(buf), &root)) return ESP_FAIL;
    const cJSON* v = cJSON_GetObjectItem(root, key);
    if (cJSON_IsString(v)) apply(v->valuestring);
    cJSON_Delete(root);
    return SendJson(req, JsonOk());
}

esp_err_t ApiBool(httpd_req_t* req, void (*apply)(bool value)) {
    char buf[256];
    cJSON* root;
    if (!ParseBody(req, buf, sizeof(buf), &root)) return ESP_FAIL;
    const cJSON* v = cJSON_GetObjectItem(root, "value");
    if (cJSON_IsBool(v)) apply(cJSON_IsTrue(v));
    cJSON_Delete(root);
    return SendJson(req, JsonOk());
}

esp_err_t ApiColor(httpd_req_t* req) {
    char buf[256];
    cJSON* root;
    if (!ParseBody(req, buf, sizeof(buf), &root)) return ESP_FAIL;
    const cJSON* hex = cJSON_GetObjectItem(root, "hex");
    if (cJSON_IsString(hex)) {
        std::string s = hex->valuestring;
        if (s == "auto") {
            face().SetEyeColor(255, 255, 255, true);
        } else if (s.size() == 7 && s[0] == '#') {
            uint32_t v = (uint32_t)strtoul(s.c_str() + 1, nullptr, 16);
            face().SetEyeColor((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF, false);
        }
    }
    cJSON_Delete(root);
    return SendJson(req, JsonOk());
}

esp_err_t ApiSay(httpd_req_t* req) {
    char buf[512];
    cJSON* root;
    if (!ParseBody(req, buf, sizeof(buf), &root)) return ESP_FAIL;
    const cJSON* text = cJSON_GetObjectItem(root, "text");
    if (cJSON_IsString(text) && text->valuestring != nullptr) {
        face().ShowSpeechBubble(text->valuestring, 6000);
    }
    cJSON_Delete(root);
    return SendJson(req, JsonOk());
}

esp_err_t ApiCameraConfig(httpd_req_t* req) {
    char buf[512];
    cJSON* root;
    if (!ParseBody(req, buf, sizeof(buf), &root)) return ESP_FAIL;
    const cJSON* url = cJSON_GetObjectItem(root, "url");
    if (cJSON_IsString(url)) IpCamera::GetInstance().SetUrl(url->valuestring);
    cJSON_Delete(root);
    return SendJson(req, JsonOk());
}

esp_err_t ApiCameraFrame(httpd_req_t* req) {
    auto& cam = IpCamera::GetInstance();
    std::vector<uint8_t> frame;
    bool ok = cam.Capture();
    if (ok) {
        frame = cam.LastFrame();
        ok = !frame.empty();
    }
    if (!ok) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_send(req, "no frame", 8);
        return ESP_OK;
    }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, (const char*)frame.data(), frame.size());
    return ESP_OK;
}

// ---------------- системная громкость ----------------
// Уровень вывода AudioCodec (динамик). Источник истины — NVS «ui» ключ «vol»
// (0..100, по умолчанию 70). Применяем сразу и переживаем перезагрузку:
// прошивка восстанавливает значение из NVS в InitializeFaceStack().

int SysVolumeGet() {
    Settings s("ui", true);
    int v = (int)s.GetInt("vol", 70);
    return v < 0 ? 0 : (v > 100 ? 100 : v);
}

void SysVolumeApply(int v) {
    v = v < 0 ? 0 : (v > 100 ? 100 : v);
    if (auto* codec = Board::GetInstance().GetAudioCodec()) {
        codec->SetOutputVolume(v);
    }
    Settings s("ui", true);
    s.SetInt("vol", v);
}

esp_err_t ApiVolumeGet(httpd_req_t* req) {
    char out[48];
    snprintf(out, sizeof(out), "{\"value\":%d}", SysVolumeGet());
    return SendJson(req, out);
}

// value — абсолютное значение; delta — шаг (кнопки ±10% на вебе)
esp_err_t ApiVolumeSet(httpd_req_t* req) {
    char buf[128];
    cJSON* root;
    if (!ParseBody(req, buf, sizeof(buf), &root)) return ESP_FAIL;
    const cJSON* v = cJSON_GetObjectItem(root, "value");
    const cJSON* d = cJSON_GetObjectItem(root, "delta");
    int nv = SysVolumeGet();
    if (cJSON_IsNumber(v)) nv = (int)v->valuedouble;
    else if (cJSON_IsNumber(d)) nv += (int)d->valuedouble;
    cJSON_Delete(root);
    SysVolumeApply(nv);
    char out[64];
    snprintf(out, sizeof(out), "{\"ok\":true,\"value\":%d}", SysVolumeGet());
    return SendJson(req, out);
}

// ---------------- яркость экрана ----------------
// value — абсолютное значение; delta — шаг; clamp 0..100 (как /api/volume).

esp_err_t ApiBrightnessGet(httpd_req_t* req) {
    char out[48];
    snprintf(out, sizeof(out), "{\"value\":%d}", FaceWebBrightnessGet());
    return SendJson(req, out);
}

esp_err_t ApiBrightnessSet(httpd_req_t* req) {
    char buf[128];
    cJSON* root;
    if (!ParseBody(req, buf, sizeof(buf), &root)) return ESP_FAIL;
    const cJSON* v = cJSON_GetObjectItem(root, "value");
    const cJSON* d = cJSON_GetObjectItem(root, "delta");
    int nv = FaceWebBrightnessGet();
    if (cJSON_IsNumber(v)) nv = (int)v->valuedouble;
    else if (cJSON_IsNumber(d)) nv += (int)d->valuedouble;
    cJSON_Delete(root);
    nv = FaceWebBrightnessApply(nv);
    char out[64];
    snprintf(out, sizeof(out), "{\"ok\":true,\"value\":%d}", nv);
    return SendJson(req, out);
}

// ---------------- радио ----------------

RadioPlayer& radio() { return RadioPlayer::GetInstance(); }

esp_err_t ApiRadioStatus(httpd_req_t* req) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "playing", radio().IsPlaying());
    cJSON_AddNumberToObject(root, "current_index", radio().CurrentIndex());
    cJSON_AddStringToObject(root, "current", radio().CurrentName().c_str());
    cJSON_AddNumberToObject(root, "volume", radio().Volume());
    cJSON* arr = cJSON_AddArrayToObject(root, "stations");
    for (auto& st : radio().GetStations()) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "name", st.name.c_str());
        cJSON_AddStringToObject(item, "url", st.url.c_str());
        cJSON_AddItemToArray(arr, item);
    }
    char* s = cJSON_PrintUnformatted(root);
    std::string body = s ? s : "{}";
    if (s) free(s);
    cJSON_Delete(root);
    return SendJson(req, body);
}

esp_err_t ApiRadioPlay(httpd_req_t* req) {
    char buf[256];
    cJSON* root;
    if (!ParseBody(req, buf, sizeof(buf), &root)) return ESP_FAIL;
    const cJSON* idx = cJSON_GetObjectItem(root, "index");
    bool ok = false;
    if (LocalMusicActive()) LocalMusicStop();
    if (cJSON_IsNumber(idx)) ok = radio().Play((int)idx->valuedouble);
    cJSON_Delete(root);
    return SendJson(req, ok ? JsonOk() : "{\"ok\":false,\"error\":\"не удалось запустить\"}");
}

esp_err_t ApiRadioStop(httpd_req_t* req) {
    if (LocalMusicActive()) LocalMusicStop();
    else radio().Stop();
    return SendJson(req, JsonOk());
}

esp_err_t ApiRadioVolume(httpd_req_t* req) {
    char buf[256];
    cJSON* root;
    if (!ParseBody(req, buf, sizeof(buf), &root)) return ESP_FAIL;
    const cJSON* v = cJSON_GetObjectItem(root, "value");
    if (cJSON_IsNumber(v)) radio().SetVolume((int)v->valuedouble);
    cJSON_Delete(root);
    return SendJson(req, JsonOk());
}

esp_err_t ApiRadioAdd(httpd_req_t* req) {
    char buf[768];
    cJSON* root;
    if (!ParseBody(req, buf, sizeof(buf), &root)) return ESP_FAIL;
    const cJSON* name = cJSON_GetObjectItem(root, "name");
    const cJSON* url = cJSON_GetObjectItem(root, "url");
    std::string err = "нужны name и url";
    if (cJSON_IsString(name) && cJSON_IsString(url)) {
        err = radio().AddStation(name->valuestring, url->valuestring);
    }
    cJSON_Delete(root);
    std::string body = err.empty() ? JsonOk() : JsonErr(err);
    return SendJson(req, body);
}

esp_err_t ApiRadioDel(httpd_req_t* req) {
    char buf[256];
    cJSON* root;
    if (!ParseBody(req, buf, sizeof(buf), &root)) return ESP_FAIL;
    const cJSON* idx = cJSON_GetObjectItem(root, "index");
    bool ok = false;
    if (cJSON_IsNumber(idx)) ok = radio().DeleteStation((int)idx->valuedouble);
    cJSON_Delete(root);
    return SendJson(req, ok ? JsonOk() : "{\"ok\":false,\"error\":\"не удалено\"}");
}

// ---------------- интернет-треки (mp3/aac по прямой ссылке) ----------------

struct WebTrackItem { std::string name; std::string url; };

static std::vector<WebTrackItem> ApiTracksGet() {
    std::vector<WebTrackItem> out;
    Settings s("tracks", true);
    int count = (int)s.GetInt("count", 0);
    char k[16];
    for (int i = 0; i < count && i < 64; ++i) {
        snprintf(k, sizeof(k), "name%d", i);
        std::string name = s.GetString(k, "");
        snprintf(k, sizeof(k), "url%d", i);
        std::string url = s.GetString(k, "");
        if (!url.empty()) out.push_back({name.empty() ? url : name, url});
    }
    return out;
}

esp_err_t ApiTracksStatus(httpd_req_t* req) {
    auto& r = RadioPlayer::GetInstance();
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "playing_oneshot", r.IsPlaying() && r.IsOneshot());
    cJSON* arr = cJSON_AddArrayToObject(root, "tracks");
    for (auto& t : ApiTracksGet()) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "name", t.name.c_str());
        cJSON_AddStringToObject(item, "url", t.url.c_str());
        cJSON_AddItemToArray(arr, item);
    }
    char* s = cJSON_PrintUnformatted(root);
    std::string body = s ? s : "{}";
    if (s) free(s);
    cJSON_Delete(root);
    return SendJson(req, body);
}

esp_err_t ApiTracksAdd(httpd_req_t* req) {
    char buf[1024];
    cJSON* root;
    if (!ParseBody(req, buf, sizeof(buf), &root)) return ESP_FAIL;
    const cJSON* name = cJSON_GetObjectItem(root, "name");
    const cJSON* url = cJSON_GetObjectItem(root, "url");
    std::string err = "нужны name и url";
    if (cJSON_IsString(name) && cJSON_IsString(url)) {
        std::string n = name->valuestring, u = url->valuestring;
        while (!n.empty() && (n.front() == ' ' || n.front() == '\t')) n.erase(n.begin());
        while (!n.empty() && (n.back() == ' ' || n.back() == '\t')) n.pop_back();
        if (u.rfind("http://", 0) != 0 && u.rfind("https://", 0) != 0) {
            err = "URL должен начинаться с http:// или https://";
        } else if (n.empty()) {
            err = "нужно название";
        } else {
            auto v = ApiTracksGet();
            if (v.size() >= 64) err = "слишком много треков";
            else {
                Settings s("tracks", true);
                char k[16];
                s.SetInt("count", (int32_t)v.size() + 1);
                snprintf(k, sizeof(k), "name%zu", v.size());
                s.SetString(k, n);
                snprintf(k, sizeof(k), "url%zu", v.size());
                s.SetString(k, u);
                err.clear();
            }
        }
    }
    cJSON_Delete(root);
    std::string body = err.empty() ? JsonOk() : JsonErr(err);
    return SendJson(req, body);
}

esp_err_t ApiTracksDel(httpd_req_t* req) {
    char buf[128];
    cJSON* root;
    if (!ParseBody(req, buf, sizeof(buf), &root)) return ESP_FAIL;
    const cJSON* idx = cJSON_GetObjectItem(root, "index");
    bool ok = false;
    if (cJSON_IsNumber(idx)) {
        auto v = ApiTracksGet();
        int i = (int)idx->valuedouble;
        if (i >= 0 && i < (int)v.size()) {
            v.erase(v.begin() + i);
            Settings s("tracks", true);
            char k[16];
            s.SetInt("count", (int32_t)v.size());
            for (int j = 0; j < (int)v.size(); ++j) {
                snprintf(k, sizeof(k), "name%d", j);
                s.SetString(k, v[j].name);
                snprintf(k, sizeof(k), "url%d", j);
                s.SetString(k, v[j].url);
            }
            ok = true;
        }
    }
    cJSON_Delete(root);
    return SendJson(req, ok ? JsonOk() : "{\"ok\":false,\"error\":\"не удалено\"}");
}

esp_err_t ApiTracksPlay(httpd_req_t* req) {
    char buf[128];
    cJSON* root;
    if (!ParseBody(req, buf, sizeof(buf), &root)) return ESP_FAIL;
    const cJSON* idx = cJSON_GetObjectItem(root, "index");
    bool ok = false;
    if (cJSON_IsNumber(idx)) {
        auto v = ApiTracksGet();
        int i = (int)idx->valuedouble;
        if (i >= 0 && i < (int)v.size()) {
            ok = RadioPlayer::GetInstance().PlayUrl(v[i].url, v[i].name, true);
        }
    }
    cJSON_Delete(root);
    return SendJson(req, ok ? JsonOk() : "{\"ok\":false,\"error\":\"не удалось запустить\"}");
}

// ---------------- глаза ↔ погода, калибровка тача ----------------

esp_err_t ApiUiFace(httpd_req_t* req) {
    char buf[128];
    cJSON* root;
    if (!ParseBody(req, buf, sizeof(buf), &root)) return ESP_FAIL;
    const cJSON* sup = cJSON_GetObjectItem(root, "suppressed");
    if (cJSON_IsBool(sup)) {
        LcdUI::GetInstance().SetFaceSuppressed(cJSON_IsTrue(sup));
    }
    cJSON_Delete(root);
    return SendJson(req, JsonOk());
}

esp_err_t ApiUiTouch(httpd_req_t* req) {
    char buf[256];
    cJSON* root;
    if (!ParseBody(req, buf, sizeof(buf), &root)) return ESP_FAIL;
    const cJSON* dx = cJSON_GetObjectItem(root, "dx");
    const cJSON* dy = cJSON_GetObjectItem(root, "dy");
    const cJSON* fx = cJSON_GetObjectItem(root, "flipx");
    const cJSON* fy = cJSON_GetObjectItem(root, "flipy");
    int dxv = cJSON_IsNumber(dx) ? (int)dx->valuedouble : 0;
    int dyv = cJSON_IsNumber(dy) ? (int)dy->valuedouble : 0;
    bool fxv = cJSON_IsTrue(fx);
    bool fyv = cJSON_IsTrue(fy);
    cJSON_Delete(root);
    LcdUiTouchSaveCalib(dxv, dyv, fxv, fyv);
    return SendJson(req, JsonOk());
}

esp_err_t ApiUiTouchTest(httpd_req_t* req) {
    LcdUiTouchTest(true);
    return SendJson(req, JsonOk());
}
esp_err_t ApiUiTouchAuto(httpd_req_t* req) {
    LcdUiTouchAutoStart();
    return SendJson(req, JsonOk());
}

// ---------------- экран: погода / фон / позиция глаз / музыка с SD ----------------


esp_err_t ApiUiStatus(httpd_req_t* req) {
    auto& w = Weather::GetInstance();
    auto wd = w.Get();
    int ex, ey;
    FaceEngine::GetInstance().GetCanvasPos(ex, ey);
    auto& r = RadioPlayer::GetInstance();
    auto& m = SdMusic::GetInstance();
    int tdx, tdy; bool tfx, tfy;
    LcdUiTouchGetCalib(tdx, tdy, tfx, tfy);
    auto& ui = LcdUI::GetInstance();
    std::string pages, skills;
    for (int i = 0; i < 4; ++i) {
        pages += (i ? "," : "");
        pages += ui.IsPageOn(i) ? "1" : "0";
    }
    for (int i = 0; i < LcdUI::SkillCount(); ++i) {
        skills += (i ? "," : "");
        skills += ui.IsSkillOn(i) ? "1" : "0";
    }
    // Города: имена и признаки «есть данные» — имена экранируем, кавычка в
    // названии города ломала разбор ответа браузером
    std::string cities("[");
    std::string cities_ok("[");
    auto names = w.GetCities();
    auto valid = w.GetCitiesValid();
    for (size_t i = 0; i < names.size(); ++i) {
        if (i) { cities += ','; cities_ok += ','; }
        cities += JsonStr(names[i]);
        cities_ok += (i < valid.size() && valid[i]) ? "true" : "false";
    }
    cities += ']';
    cities_ok += ']';
    // индекс показанного города ищем по имени снимка, а не отдельным вызовом:
    // ротация не успеет разойтись с данными в ответе
    int cur_index = 0;
    for (size_t i = 0; i < names.size(); ++i) {
        if (names[i] == wd.city) { cur_index = (int)i; break; }
    }
    std::string city_js = JsonStr(wd.city);       // город показываемых данных
    std::string title_js = JsonStr(m.CurrentTitle());
    // httpd-таск имеет маленький стек, а -Werror=frame-larger-than=1536 режет
    // кадровые буферы. Собираем JSON в heap (std::string), чтобы кадр функции
    // оставался маленьким.
    std::string out(2048, '\0');
    int n = snprintf(&out[0], out.size(),
        "{\"city\":%s,\"cities\":%s,\"cities_ok\":%s,\"city_index\":%d,\"bg\":%d,"
        "\"eyes\":{\"x\":%d,\"y\":%d,\"suppressed\":%s},"
        "\"touch\":{\"dx\":%d,\"dy\":%d,\"flipx\":%s,\"flipy\":%s},"
        "\"weather\":{\"valid\":%s,\"temp\":%.1f,\"code\":%d,\"hum\":%d,\"wind\":%.0f,"
        "\"tmin\":%.1f,\"tmax\":%.1f,\"desc\":\"%s\"},"
        "\"music\":{\"mounted\":%s,\"count\":%d,\"playing\":%s,\"index\":%d,\"title\":%s,\"eq\":[%d,%d,%d]},"
        "\"radio\":{\"playing\":%s,\"current\":%d},"
        "\"volume\":%d,\"brightness\":%d,\"wall_on\":%s,\"weather_on\":%s,\"pages\":[%s],\"skills\":[%s],"
        "\"sleep_min\":%d}",
        city_js.c_str(), cities.c_str(), cities_ok.c_str(), cur_index, ui.GetBackground(), ex, ey,
        FaceEngine::GetInstance().IsSuppressed() ? "true" : "false",
        tdx, tdy, tfx ? "true" : "false", tfy ? "true" : "false",
        wd.valid ? "true" : "false", wd.temp, wd.code, wd.humidity, wd.wind,
        wd.temp_min, wd.temp_max, wd.valid ? Weather::CodeToRu(wd.code) : "",
        m.IsMounted() ? "true" : "false", m.FileCount(),
        m.IsPlaying() ? "true" : "false", m.CurrentIndex(),
        title_js.c_str(), m.Eq(0), m.Eq(1), m.Eq(2),
        r.IsPlaying() ? "true" : "false", r.CurrentIndex(),
        SysVolumeGet(), FaceWebBrightnessGet(), ui.IsWallOn() ? "true" : "false",
        ui.IsWeatherOn() ? "true" : "false", pages.c_str(), skills.c_str(),
        ui.GetSleepMinutes());
    if (n < 0) n = 0; else if ((size_t)n >= out.size()) n = (int)out.size() - 1;
    out.resize((size_t)n);
    return SendJson(req, out);
}

// Читаем строку из тела запроса без риска разыменовать отсутствующее поле
std::string BodyStr(const cJSON* root, const char* key) {
    const cJSON* item = cJSON_GetObjectItem(root, key);
    if (!cJSON_IsString(item) || item->valuestring == nullptr) return std::string();
    return item->valuestring;
}

int BodyInt(const cJSON* root, const char* key, int fallback) {
    const cJSON* item = cJSON_GetObjectItem(root, key);
    return cJSON_IsNumber(item) ? (int)item->valuedouble : fallback;
}

// {"city":"..."} — оставить только этот город (старое поведение «Сохранить»)
esp_err_t ApiUiCity(httpd_req_t* req) {
    char buf[256];
    cJSON* root = nullptr;
    if (!ParseBody(req, buf, sizeof(buf), &root)) {
        return SendJson(req, JsonErr("тело запроса пустое или не JSON"));
    }
    std::string city = BodyStr(root, "city");
    cJSON_Delete(root);
    // ВАЖНО: не делаем HTTP-запросы из таска httpd — стек маленький, плата
    // уходила в reboot. Города здесь только правятся: погодная задача сама
    // геокодирует новый город, запросит его данные и запишет их в NVS.
    std::string err = Weather::GetInstance().SetCity(city);
    return SendJson(req, err.empty() ? JsonOk() : JsonErr(err));
}

// {"city":"..."} — добавить город в список (не больше шести)
esp_err_t ApiUiCityAdd(httpd_req_t* req) {
    char buf[256];
    cJSON* root = nullptr;
    if (!ParseBody(req, buf, sizeof(buf), &root)) {
        return SendJson(req, JsonErr("тело запроса пустое или не JSON"));
    }
    std::string city = BodyStr(root, "city");
    cJSON_Delete(root);
    std::string err = Weather::GetInstance().AddCity(city);
    return SendJson(req, err.empty() ? JsonOk() : JsonErr(err));
}

// {"index":N} — удалить город из списка
esp_err_t ApiUiCityDel(httpd_req_t* req) {
    char buf[128];
    cJSON* root = nullptr;
    if (!ParseBody(req, buf, sizeof(buf), &root)) {
        return SendJson(req, JsonErr("тело запроса пустое или не JSON"));
    }
    int index = BodyInt(root, "index", -1);
    cJSON_Delete(root);
    std::string err = Weather::GetInstance().DeleteCity(index);
    return SendJson(req, err.empty() ? JsonOk() : JsonErr(err));
}

// {"index":N} — показать данные этого города прямо сейчас
esp_err_t ApiUiCityCurrent(httpd_req_t* req) {
    char buf[128];
    cJSON* root = nullptr;
    if (!ParseBody(req, buf, sizeof(buf), &root)) {
        return SendJson(req, JsonErr("тело запроса пустое или не JSON"));
    }
    int index = BodyInt(root, "index", -1);
    cJSON_Delete(root);
    Weather::GetInstance().SetCurrent(index);
    return SendJson(req, JsonOk());
}

esp_err_t ApiUiBg(httpd_req_t* req) {
    char buf[128];
    cJSON* root = nullptr;
    if (!ParseBody(req, buf, sizeof(buf), &root)) return ESP_FAIL;
    // без поля preset (или не число) GetObjectItem возвращает nullptr —
    // разыменование валило прошивку
    const cJSON* preset_item = cJSON_GetObjectItem(root, "preset");
    if (!cJSON_IsNumber(preset_item)) {
        cJSON_Delete(root);
        httpd_resp_set_status(req, "400 Bad Request");
        return SendJson(req, JsonErr("нет числа preset"));
    }
    int preset = (int)preset_item->valuedouble;
    cJSON_Delete(root);
    lvgl_port_lock(3000);
    LcdUI::GetInstance().SetBackground(preset);
    lvgl_port_unlock();
    return SendJson(req, JsonOk());
}

// Заставка вкл/выкл (выкл — сплошной тёмный фон вместо градиента)
esp_err_t ApiUiWall(httpd_req_t* req) {
    char buf[128];
    cJSON* root = nullptr;
    if (!ParseBody(req, buf, sizeof(buf), &root)) return ESP_FAIL;
    const cJSON* on = cJSON_GetObjectItem(root, "on");
    bool v = cJSON_IsBool(on) ? cJSON_IsTrue(on) : true;
    cJSON_Delete(root);
    lvgl_port_lock(3000);
    LcdUI::GetInstance().SetWallOn(v);
    lvgl_port_unlock();
    return SendJson(req, JsonOk());
}

// Карточка погоды на странице глаз
esp_err_t ApiUiWeather(httpd_req_t* req) {
    char buf[128];
    cJSON* root = nullptr;
    if (!ParseBody(req, buf, sizeof(buf), &root)) return ESP_FAIL;
    const cJSON* on = cJSON_GetObjectItem(root, "on");
    bool v = cJSON_IsBool(on) ? cJSON_IsTrue(on) : true;
    cJSON_Delete(root);
    lvgl_port_lock(3000);
    LcdUI::GetInstance().SetWeatherOn(v);
    lvgl_port_unlock();
    return SendJson(req, JsonOk());
}

// Сонный режим: минуты бездействия до отключения подсветки (0 — выключено)
esp_err_t ApiUiSleep(httpd_req_t* req) {
    char buf[128];
    cJSON* root = nullptr;
    if (!ParseBody(req, buf, sizeof(buf), &root)) return ESP_FAIL;
    int minutes = BodyInt(root, "minutes", -1);
    cJSON_Delete(root);
    if (minutes < 0) {
        httpd_resp_set_status(req, "400 Bad Request");
        return SendJson(req, JsonErr("нужно число minutes"));
    }
    lvgl_port_lock(3000);
    LcdUI::GetInstance().SetSleepMinutes(minutes);
    int saved = LcdUI::GetInstance().GetSleepMinutes();
    lvgl_port_unlock();
    char out[64];
    snprintf(out, sizeof(out), "{\"ok\":true,\"minutes\":%d}", saved);
    return SendJson(req, out);
}

// Видимость страницы (глаза/радио/музыка/скиллы). Последнюю видимую не глушим.
esp_err_t ApiUiPage(httpd_req_t* req) {
    char buf[128];
    cJSON* root = nullptr;
    if (!ParseBody(req, buf, sizeof(buf), &root)) return ESP_FAIL;
    const cJSON* idx = cJSON_GetObjectItem(root, "index");
    const cJSON* on = cJSON_GetObjectItem(root, "on");
    int i = cJSON_IsNumber(idx) ? (int)idx->valuedouble : -1;
    bool v = cJSON_IsBool(on) ? cJSON_IsTrue(on) : true;
    cJSON_Delete(root);
    lvgl_port_lock(3000);
    bool ok = LcdUI::GetInstance().SetPageOn(i, v);
    lvgl_port_unlock();
    return SendJson(req, ok ? JsonOk()
        : "{\"ok\":false,\"error\":\"нельзя скрыть единственную видимую страницу\"}");
}

// Видимость кнопки скилла на экране «Скиллы» (страница перестраивается сразу)
esp_err_t ApiUiSkill(httpd_req_t* req) {
    char buf[128];
    cJSON* root = nullptr;
    if (!ParseBody(req, buf, sizeof(buf), &root)) return ESP_FAIL;
    const cJSON* idx = cJSON_GetObjectItem(root, "index");
    const cJSON* on = cJSON_GetObjectItem(root, "on");
    int i = cJSON_IsNumber(idx) ? (int)idx->valuedouble : -1;
    bool v = cJSON_IsBool(on) ? cJSON_IsTrue(on) : true;
    cJSON_Delete(root);
    lvgl_port_lock(3000);
    bool ok = LcdUI::GetInstance().SetSkillOn(i, v);
    lvgl_port_unlock();
    return SendJson(req, ok ? JsonOk() : "{\"ok\":false,\"error\":\"нет такой кнопки\"}");
}

esp_err_t ApiUiEyes(httpd_req_t* req) {
    char buf[128];
    cJSON* root = nullptr;
    if (!ParseBody(req, buf, sizeof(buf), &root)) return ESP_FAIL;
    // то же, что у preset: без полей x/y GetObjectItem возвращает nullptr
    const cJSON* xi = cJSON_GetObjectItem(root, "x");
    const cJSON* yi = cJSON_GetObjectItem(root, "y");
    if (!cJSON_IsNumber(xi) || !cJSON_IsNumber(yi)) {
        cJSON_Delete(root);
        httpd_resp_set_status(req, "400 Bad Request");
        return SendJson(req, JsonErr("нужны числа x и y"));
    }
    int x = (int)xi->valuedouble;
    int y = (int)yi->valuedouble;
    cJSON_Delete(root);
    lvgl_port_lock(3000);
    if (x < 0) {
        FaceEngine::GetInstance().ResetCanvasPos();  // сброс в центр по вертикали
    } else {
        FaceEngine::GetInstance().SetCanvasPos(x, y);
    }
    lvgl_port_unlock();
    return SendJson(req, JsonOk());
}

esp_err_t ApiMusicEq(httpd_req_t* req) {
    char buf[256];
    cJSON* root = nullptr;
    if (!ParseBody(req, buf, sizeof(buf), &root)) return ESP_FAIL;
    cJSON* low = cJSON_GetObjectItem(root, "low");
    cJSON* mid = cJSON_GetObjectItem(root, "mid");
    cJSON* high = cJSON_GetObjectItem(root, "high");
    if (!low || !mid || !high) {
        cJSON_Delete(root);
        return SendJson(req, "{\"ok\":false,\"error\":\"need low/mid/high\"}");
    }
    SdMusic::GetInstance().SetEq(low->valueint, mid->valueint, high->valueint);
    cJSON_Delete(root);
    return SendJson(req, JsonOk());
}

esp_err_t ApiMusicStatus(httpd_req_t* req) {
    auto& m = SdMusic::GetInstance();
    // название трека — свободный текст (имя файла на SD, серверный nowplaying):
    // кавычка в нём ломала разбор ответа. Экранируем; буфер в куче, как в
    // /api/ui/status (кадр таска httpd маленький, -Werror=frame-larger-than=1536).
    std::string title_js = JsonStr(m.CurrentTitle());
    std::string out(1024, '\0');
    int n = snprintf(&out[0], out.size(),
        "{\"mounted\":%s,\"count\":%d,\"playing\":%s,\"paused\":%s,\"index\":%d,"
        "\"title\":%s,\"pos\":%d,\"dur\":%d,\"shuffle\":%s,\"repeat\":%s,"
        "\"eq\":[%d,%d,%d]}",
        m.IsMounted() ? "true" : "false", m.FileCount(),
        m.IsPlaying() ? "true" : "false", m.IsPaused() ? "true" : "false",
        m.CurrentIndex(), title_js.c_str(),
        m.PositionSec(), m.DurationSec(),
        m.Shuffle() ? "true" : "false", m.Repeat() ? "true" : "false",
        m.Eq(0), m.Eq(1), m.Eq(2));
    if (n < 0) n = 0; else if ((size_t)n >= out.size()) n = (int)out.size() - 1;
    out.resize((size_t)n);
    return SendJson(req, out);
}

esp_err_t ApiMusicScan(httpd_req_t* req) {
    bool ok = SdMusic::GetInstance().MountAndScan();
    return SendJson(req, ok ? JsonOk() : "{\"ok\":false,\"error\":\"SD не смонтирована\"}");
}

// ---------------- микрофон: настройки PGA/ADC boost/AGC и метрики ----------------
// GET /api/mic — текущие настройки (NVS «mic») + последний снимок уровня сигнала.
// POST /api/mic — частичное обновление {pga_db, boost_db, agc, agc_mode,
// agc_gain_db, agc_target_dbfs}; PGA/boost применяются к ES8311 сразу,
// смена AGC-полей пересоздаёт AFE в AfeAudioEngine::ProcessingTask.
std::string MicStatusJson() {
    MicTuningConfig c = MicTuning::Get();
    MicMetricsSnapshot m = MicTuning::GetMetrics();
    std::string out(768, '\0');
    int n = snprintf(&out[0], out.size(),
        "{\"ok\":true,\"pga_db\":%d,\"boost_db\":%d,\"agc\":%s,\"agc_mode\":%d,"
        "\"agc_gain_db\":%d,\"agc_target_dbfs\":%d,\"test\":%s,"
        "\"metrics\":{\"raw_peak_db\":%.1f,\"raw_rms_db\":%.1f,\"raw_clip_pct\":%.2f,"
        "\"afe_peak_db\":%.1f,\"afe_rms_db\":%.1f,\"afe_clip_pct\":%.2f,"
        "\"vad\":%d,\"updated_ms\":%u}}",
        c.pga_db, c.boost_db, c.agc ? "true" : "false", c.agc_mode,
        c.agc_gain_db, c.agc_target_dbfs,
        MicTuning::MetricsEnabled() ? "true" : "false",
        (double)m.raw_peak_db, (double)m.raw_rms_db, (double)m.raw_clip_pct,
        (double)m.afe_peak_db, (double)m.afe_rms_db, (double)m.afe_clip_pct,
        m.vad, (unsigned)m.updated_ms);
    if (n < 0) n = 0; else if ((size_t)n >= out.size()) n = (int)out.size() - 1;
    out.resize((size_t)n);
    return out;
}

esp_err_t ApiMicGet(httpd_req_t* req) {
    return SendJson(req, MicStatusJson());
}

// POST /api/mic/test — старт/остановка теста микрофона (сбор метрик и лог).
esp_err_t ApiMicTest(httpd_req_t* req) {
    char buf[128];
    cJSON* root = nullptr;
    if (!ParseBody(req, buf, sizeof(buf), &root)) {
        return SendJson(req, JsonErr("bad json"));
    }
    const cJSON* it = cJSON_GetObjectItem(root, "enabled");
    bool on = cJSON_IsBool(it) ? cJSON_IsTrue(it) : (it && it->valueint != 0);
    cJSON_Delete(root);
    MicTuning::SetMetricsEnabled(on);
    return SendJson(req, MicStatusJson());
}

esp_err_t ApiMicSet(httpd_req_t* req) {
    char buf[256];
    cJSON* root = nullptr;
    if (!ParseBody(req, buf, sizeof(buf), &root)) {
        return SendJson(req, JsonErr("bad json"));
    }
    MicTuningConfig old_cfg = MicTuning::Get();
    MicTuningConfig cfg = old_cfg;
    const cJSON* it = nullptr;
    if ((it = cJSON_GetObjectItem(root, "pga_db")) != nullptr) cfg.pga_db = it->valueint;
    if ((it = cJSON_GetObjectItem(root, "boost_db")) != nullptr) cfg.boost_db = it->valueint;
    if ((it = cJSON_GetObjectItem(root, "agc")) != nullptr) {
        cfg.agc = cJSON_IsBool(it) ? cJSON_IsTrue(it) : it->valueint != 0;
    }
    if ((it = cJSON_GetObjectItem(root, "agc_mode")) != nullptr) cfg.agc_mode = it->valueint;
    if ((it = cJSON_GetObjectItem(root, "agc_gain_db")) != nullptr) cfg.agc_gain_db = it->valueint;
    if ((it = cJSON_GetObjectItem(root, "agc_target_dbfs")) != nullptr) {
        cfg.agc_target_dbfs = it->valueint;
    }
    cJSON_Delete(root);

    cfg = MicTuning::Clamp(cfg);
    MicTuning::Save(cfg);
    bool agc_changed = cfg.agc != old_cfg.agc || cfg.agc_mode != old_cfg.agc_mode ||
                       cfg.agc_gain_db != old_cfg.agc_gain_db ||
                       cfg.agc_target_dbfs != old_cfg.agc_target_dbfs;
    // -fno-rtti: dynamic_cast недоступен. Плата Freenove 2.8" LCD всегда
    // использует Es8311AudioCodec, поэтому static_cast безопасен; при замене
    // кодека в UpdateDeviceState всё равно применятся значения из MicTuning.
    if (auto* codec = Board::GetInstance().GetAudioCodec()) {
        static_cast<Es8311AudioCodec*>(codec)->ApplyMicTuning();
    }
    if (agc_changed) {
        MicTuning::RequestAfeReload();
    }
    return SendJson(req, MicStatusJson());
}

// ---------------- задачи: прокси на сервер (/device/tasks) ----------------
// Вкладка «Задачи» локальной страницы проксирует запросы на сервер :8003 с
// токеном из NVS («tasks»/«token»). URL сервера — NVS «tasks»/«url»; если
// пусто, хост берётся из websocket.url (порт :8003, как у локальной музыки).

std::string TasksBaseUrl() {
    std::string url;
    {
        Settings s("tasks", false);
        url = s.GetString("url", "");
    }
    while (!url.empty() && url.back() == '/') url.pop_back();
    if (!url.empty()) return url;
    {
        Settings s("websocket", false);
        url = s.GetString("url", "");
    }
    auto scheme = url.find("://");
    if (scheme != std::string::npos) url = url.substr(scheme + 3);
    auto slash = url.find('/');
    if (slash != std::string::npos) url = url.substr(0, slash);
    auto colon = url.rfind(':');
    if (colon != std::string::npos) url = url.substr(0, colon);
    if (url.empty()) return "http://ttgg.mooo.com:8003";
    return "http://" + url + ":8003";
}

std::string TasksToken() {
    Settings s("tasks", false);
    return s.GetString("token", "");
}

bool TasksHttp(const char* method, const std::string& path, const std::string& req_body,
               std::string& resp_body, int& status_code) {
    status_code = 0;
    resp_body.clear();
    if (!WifiManager::GetInstance().IsConnected()) return false;
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) return false;
    auto http = network->CreateHttp(0);
    if (!http) return false;
    const std::string url = TasksBaseUrl() + path;
    http->SetTimeout(12000);
    http->SetHeader("Accept", "application/json");
    http->SetHeader("Accept-Encoding", "identity");
    const std::string token = TasksToken();
    if (!token.empty()) http->SetHeader("X-Tasks-Token", token);
    std::string mac = SystemInfo::GetMacAddress();
    if (!mac.empty()) http->SetHeader("X-Device-Mac", mac);
    if (method[0] == 'P') {
        http->SetHeader("Content-Type", "application/json");
        http->SetContent(std::string(req_body));
    }
    auto opened = http->Open(method, url);
    if (!opened) {
        ESP_LOGW(TAG, "tasks http open failed: %s", url.c_str());
        http->Close();
        return false;
    }
    auto status = http->GetStatusCode();
    status_code = status ? *status : 0;
    char buf[512];
    while (true) {
        auto n = http->Read(buf, sizeof(buf));
        if (!n || *n <= 0) break;
        resp_body.append(buf, (size_t)*n);
        if (resp_body.size() > 64 * 1024) break;
    }
    http->Close();
    return true;
}

esp_err_t ApiTasksConfigGet(httpd_req_t* req) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "url", TasksBaseUrl().c_str());
    cJSON_AddStringToObject(root, "token", TasksToken().c_str());
    char* s = cJSON_PrintUnformatted(root);
    std::string body = s ? s : "{}";
    if (s) free(s);
    cJSON_Delete(root);
    return SendJson(req, body);
}

esp_err_t ApiTasksConfigPost(httpd_req_t* req) {
    char buf[512];
    cJSON* root;
    if (!ParseBody(req, buf, sizeof(buf), &root)) {
        return SendJson(req, JsonErr("bad json"));
    }
    Settings s("tasks", true);
    const cJSON* u = cJSON_GetObjectItem(root, "url");
    if (cJSON_IsString(u)) s.SetString("url", u->valuestring ? u->valuestring : "");
    const cJSON* t = cJSON_GetObjectItem(root, "token");
    if (cJSON_IsString(t)) s.SetString("token", t->valuestring ? t->valuestring : "");
    cJSON_Delete(root);
    return SendJson(req, JsonOk());
}

esp_err_t ApiTasksGet(httpd_req_t* req) {
    std::string body;
    int status = 0;
    if (!TasksHttp("GET", "/device/tasks?include_done=1", "", body, status)) {
        return SendJson(req, JsonErr("нет связи с сервером"));
    }
    if (status == 401) return SendJson(req, JsonErr("сервер не авторизовал устройство"));
    if (body.empty()) return SendJson(req, JsonErr("пустой ответ сервера"));
    return SendJson(req, body);
}

esp_err_t ApiTasksPost(httpd_req_t* req) {
    int len = req->content_len;
    if (len <= 0 || len > 8192) return SendJson(req, JsonErr("bad body"));
    std::string in((size_t)len, '\0');
    int got = 0;
    while (got < len) {
        int n = httpd_req_recv(req, &in[0] + got, (size_t)(len - got));
        if (n <= 0) return SendJson(req, JsonErr("bad body"));
        got += n;
    }
    std::string body;
    int status = 0;
    if (!TasksHttp("POST", "/device/tasks", in, body, status)) {
        return SendJson(req, JsonErr("нет связи с сервером"));
    }
    if (status == 401) return SendJson(req, JsonErr("сервер не авторизовал устройство"));
    if (body.empty()) return SendJson(req, JsonErr("пустой ответ сервера"));
    if (status == 200) LcdUiRequestTasksRefresh();
    return SendJson(req, body);
}

// Фоновый опрос задач: раз в ~15 с (из цикла FaceWeb::StartTask).
// 1) иконка будильника в таскбаре, если есть активные напоминания;
// 2) если напоминание наступило, а WS-коннект закрыт (устройство в Idle
//    отключается — планировщик сервера доставить не может), открываем
//    свежую сессию фразой «наступившие напоминания»: серверный скилл
//    «Задачи» отдаст текст напоминания в TTS.
void TasksPollOnce() {
    if (!WifiManager::GetInstance().IsConnected()) return;
    std::string body;
    int status = 0;
    if (!TasksHttp("GET", "/device/tasks", "", body, status) ||
        status != 200 || body.empty()) {
        static uint32_t s_last_err_log_ms = 0;
        uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
        if (s_last_err_log_ms == 0 || (now_ms - s_last_err_log_ms) >= 300000) {
            s_last_err_log_ms = now_ms;
            ESP_LOGW(TAG, "tasks poll failed: status=%d", status);
        }
        return;
    }
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) return;
    const cJSON* okj = cJSON_GetObjectItem(root, "ok");
    if (!cJSON_IsTrue(okj)) {
        cJSON_Delete(root);
        return;
    }
    const cJSON* nowj = cJSON_GetObjectItem(root, "now");
    const double now = cJSON_IsNumber(nowj) ? nowj->valuedouble
                                              : (double)time(nullptr);
    bool due_now = false;
    std::vector<LcdTaskItem> items;
    const cJSON* tasks = cJSON_GetObjectItem(root, "tasks");
    if (cJSON_IsArray(tasks)) {
        const cJSON* it = nullptr;
        cJSON_ArrayForEach(it, tasks) {
            const cJSON* done = cJSON_GetObjectItem(it, "done");
            if (cJSON_IsTrue(done)) continue;
            const cJSON* idj = cJSON_GetObjectItem(it, "id");
            const cJSON* titlej = cJSON_GetObjectItem(it, "title");
            const cJSON* rem = cJSON_GetObjectItem(it, "remind_at");
            const cJSON* due = cJSON_GetObjectItem(it, "due");
            const cJSON* ann = cJSON_GetObjectItem(it, "announced_at");
            const cJSON* rep = cJSON_GetObjectItem(it, "repeat");
            if (items.size() < 50) {
                LcdTaskItem item;
                item.id = (cJSON_IsString(idj) && idj->valuestring) ? idj->valuestring : "";
                item.title = (cJSON_IsString(titlej) && titlej->valuestring)
                                 ? titlej->valuestring
                                 : "";
                long long when = 0;
                if (cJSON_IsNumber(rem) && rem->valuedouble > 0) {
                    when = (long long)rem->valuedouble;
                } else if (cJSON_IsNumber(due) && due->valuedouble > 0) {
                    when = (long long)due->valuedouble;
                }
                item.when = when;
                item.has_when = when > 0;
                item.announced = cJSON_IsNumber(ann);
                item.repeat = (cJSON_IsString(rep) && rep->valuestring) ? rep->valuestring : "";
                if (!item.id.empty()) items.push_back(std::move(item));
            }
            if (!cJSON_IsNumber(rem) || rem->valuedouble <= 0) continue;
            if (!cJSON_IsNumber(ann) && rem->valuedouble <= now + 1.0) {
                due_now = true;
            }
        }
    }
    cJSON_Delete(root);
    LcdUiSetTasks(items);
    LcdUiSetAlarmActive(!items.empty());
    if (!due_now) return;
    static uint32_t s_last_trigger_ms = 0;
    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
    if (s_last_trigger_ms != 0 && (now_ms - s_last_trigger_ms) < 3000) return;
    if (LocalMusicActive()) return;
    if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) return;
    if (Application::GetInstance().IsAudioChannelOpen()) return;
    s_last_trigger_ms = now_ms;
    ESP_LOGI(TAG, "due task reminder -> playback session");
    XiaozhiSendSkillText("наступившие напоминания");
}

// ---------------- «сейчас играет» для серверных навыков ----------------
// Навык (music/wave/story) шлёт точное название проигрываемого трека:
//   POST /api/nowplaying  {"text":"Название исполнителя"}
// Пустой text (или {"text":""}) = сброс — строка исчезнет на экране глаз.
// Само отображение и приоритеты (радио/SD/эфир) считает LVGL-таймер в lcd_ui.
esp_err_t ApiNowPlayingPost(httpd_req_t* req) {
    char buf[512];
    cJSON* root = nullptr;
    if (!ParseBody(req, buf, sizeof(buf), &root)) return ESP_FAIL;
    const cJSON* t = cJSON_GetObjectItem(root, "text");
    std::string title = (cJSON_IsString(t) && t->valuestring) ? t->valuestring : std::string();
    cJSON_Delete(root);
    LcdUiPushNowPlaying(title);
    return SendJson(req, JsonOk());
}

esp_err_t ApiNowPlayingGet(httpd_req_t* req) {
    std::string title = LcdUiGetNowPlaying();
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "text", title.c_str());
    char* s = cJSON_PrintUnformatted(root);
    std::string body = s ? s : "{}";
    if (s) free(s);
    cJSON_Delete(root);
    return SendJson(req, body);
}

esp_err_t IndexHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, kIndexHtml, strlen(kIndexHtml));
}

httpd_uri_t gUris[] = {
    {"/", HTTP_GET, IndexHandler, nullptr},
    {"/api/status", HTTP_GET, ApiStatus, nullptr},
    {"/api/eyes/list", HTTP_GET, ApiEyesList, nullptr},
    {"/api/eyes/emotion", HTTP_POST,
     [](httpd_req_t* r){ return ApiSimple(r, "name", [](const char* v){ face().SetEmotion(v); }); }, nullptr},
    {"/api/eyes/scene", HTTP_POST,
     [](httpd_req_t* r){ return ApiSimple(r, "name", [](const char* v){ face().PlayScene(v); }); }, nullptr},
    {"/api/eyes/color", HTTP_POST, ApiColor, nullptr},
    {"/api/eyes/say", HTTP_POST, ApiSay, nullptr},
    {"/api/eyes/enabled", HTTP_POST,
     [](httpd_req_t* r){ return ApiBool(r, [](bool v){ face().SetEnabled(v); }); }, nullptr},
    {"/api/eyes/idle_cycle", HTTP_POST,
     [](httpd_req_t* r){ return ApiBool(r, [](bool v){ face().SetIdleCycle(v); }); }, nullptr},
    {"/api/eyes/night_dim", HTTP_POST,
     [](httpd_req_t* r){ return ApiBool(r, [](bool v){ face().SetNightDimming(v); }); }, nullptr},
    {"/api/camera/config", HTTP_POST, ApiCameraConfig, nullptr},
    {"/api/camera/frame", HTTP_GET, ApiCameraFrame, nullptr},
    {"/api/radio", HTTP_GET, ApiRadioStatus, nullptr},
    {"/api/radio/play", HTTP_POST, ApiRadioPlay, nullptr},
    {"/api/radio/stop", HTTP_POST, ApiRadioStop, nullptr},
    {"/api/radio/volume", HTTP_POST, ApiRadioVolume, nullptr},
    {"/api/radio/add", HTTP_POST, ApiRadioAdd, nullptr},
    {"/api/radio/del", HTTP_POST, ApiRadioDel, nullptr},
    {"/api/ui/status", HTTP_GET, ApiUiStatus, nullptr},
    {"/api/ui/city", HTTP_POST, ApiUiCity, nullptr},
    {"/api/ui/city/add", HTTP_POST, ApiUiCityAdd, nullptr},
    {"/api/ui/city/del", HTTP_POST, ApiUiCityDel, nullptr},
    {"/api/ui/city/current", HTTP_POST, ApiUiCityCurrent, nullptr},
    {"/api/ui/bg", HTTP_POST, ApiUiBg, nullptr},
    {"/api/ui/eyes", HTTP_POST, ApiUiEyes, nullptr},
    {"/api/music", HTTP_GET, ApiMusicStatus, nullptr},
    {"/api/music/scan", HTTP_POST, ApiMusicScan, nullptr},
    {"/api/music/eq", HTTP_POST, ApiMusicEq, nullptr},
    {"/api/mic", HTTP_GET, ApiMicGet, nullptr},
    {"/api/mic", HTTP_POST, ApiMicSet, nullptr},
    {"/api/mic/test", HTTP_POST, ApiMicTest, nullptr},
    {"/api/tracks", HTTP_GET, ApiTracksStatus, nullptr},
    {"/api/tracks/add", HTTP_POST, ApiTracksAdd, nullptr},
    {"/api/tracks/del", HTTP_POST, ApiTracksDel, nullptr},
    {"/api/tracks/play", HTTP_POST, ApiTracksPlay, nullptr},
    {"/api/ui/face", HTTP_POST, ApiUiFace, nullptr},
    {"/api/ui/touch", HTTP_POST, ApiUiTouch, nullptr},
    {"/api/ui/touch_test", HTTP_POST, ApiUiTouchTest, nullptr},
    {"/api/ui/touch_auto", HTTP_POST, ApiUiTouchAuto, nullptr},
    {"/api/volume", HTTP_GET, ApiVolumeGet, nullptr},
    {"/api/volume", HTTP_POST, ApiVolumeSet, nullptr},
    {"/api/brightness", HTTP_GET, ApiBrightnessGet, nullptr},
    {"/api/brightness", HTTP_POST, ApiBrightnessSet, nullptr},
    {"/api/ui/wall", HTTP_POST, ApiUiWall, nullptr},
    {"/api/ui/weather", HTTP_POST, ApiUiWeather, nullptr},
    {"/api/ui/sleep", HTTP_POST, ApiUiSleep, nullptr},
    {"/api/ui/page", HTTP_POST, ApiUiPage, nullptr},
    {"/api/ui/skill", HTTP_POST, ApiUiSkill, nullptr},
    {"/api/nowplaying", HTTP_POST, ApiNowPlayingPost, nullptr},
    {"/api/nowplaying", HTTP_GET, ApiNowPlayingGet, nullptr},
    {"/api/tasks/config", HTTP_GET, ApiTasksConfigGet, nullptr},
    {"/api/tasks/config", HTTP_POST, ApiTasksConfigPost, nullptr},
    {"/api/tasks", HTTP_GET, ApiTasksGet, nullptr},
    {"/api/tasks", HTTP_POST, ApiTasksPost, nullptr},
};

} // namespace

// ---------------- яркость экрана (/api/brightness) ----------------
// Подсветка ILI9341 — ШИМ: PwmBacklight(DISPLAY_BACKLIGHT_PIN=GPIO45,
// инверсия false, 25 кГц, LEDC timer0/ch0, 10 бит) из boards/common/backlight.cc.
// Здесь только NVS «ui»/«bright» (0..100) + вызов Backlight::SetBrightness.
// Аппаратный минимум: выход не инвертирован, duty 0 = чёрный экран, поэтому
// 0 трактуем как минимальный видимый уровень, а не как «выключено».

int FaceWebBrightnessGet() {
    Settings s("ui", true);
    int v = (int)s.GetInt("bright", 100);
    return v < 0 ? 0 : (v > 100 ? 100 : v);
}

int FaceWebBrightnessApply(int value) {
    value = value < 0 ? 0 : (value > 100 ? 100 : value);
    Settings s("ui", true);
    s.SetInt("bright", value);
    // Применяет LcdUiApplyBacklight: учитывает сонный режим (экран погашен —
    // не зажигаем) и ночное приглушение.
    LcdUiApplyBacklight();
    return value;
}

FaceWeb& FaceWeb::GetInstance() {
    static FaceWeb inst;
    return inst;
}

static void OnWifiDisconnected(void*, esp_event_base_t, int32_t, void*) {
    FaceWeb::GetInstance().Stop();
}

static void WifiDisconnectedRegister() {
    static bool done = false;
    if (done) return;
    done = true;
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                               &OnWifiDisconnected, nullptr);
}

void FaceWeb::Stop() {
    if (!running_.exchange(false)) return;
    httpd_handle_t s = (httpd_handle_t)server_;
    server_ = nullptr;
    if (s != nullptr) {
        httpd_stop(s);
        ESP_LOGI(TAG, "web UI stopped");
    }
}

void FaceWeb::StartTask(void* /*arg*/) {
    auto& self = GetInstance();
    // Порт 80 конфликтует с конфигурационным AP (его httpd стартует на этом же
    // порту, когда Wi-Fi не подключён). Поэтому: сервер живёт только пока есть
    // подключение; событие STA_DISCONNECTED и быстрая страховка в цикле
    // освобождают порт мгновенно (у esp-wifi-connect свой event loop,
    // событие может не дойти — поэтому страховка обязательна).
    WifiDisconnectedRegister();
    uint32_t last_poll_ms = 0;
    bool polled_once = false;
    bool prev_idle = false;
    while (true) {
        bool connected = WifiManager::GetInstance().IsConnected();
        if (connected && !self.running_) {
            httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
            cfg.max_uri_handlers = (int)(sizeof(gUris) / sizeof(gUris[0])) + 10;
            // Не даём входящим соединениям браузера занять все сокеты ESP32:
            // при 4 открытых + WS клиент задач падал с ENFILE (native=23).
            cfg.max_open_sockets = 4;
            cfg.lru_purge_enable = true;
            httpd_handle_t server = nullptr;
            if (httpd_start(&server, &cfg) == ESP_OK) {
                for (auto& uri : gUris) httpd_register_uri_handler(server, &uri);
                self.server_ = server;
                self.running_ = true;
                ESP_LOGI(TAG, "web UI started on port %d", cfg.server_port);
            }
        } else if (!connected && self.running_) {
            self.Stop();  // страховка, если событие не сработало
        }
        if (connected) {
            uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
            bool idle = Application::GetInstance().GetDeviceState() == kDeviceStateIdle;
            // Опрашивать HTTP можно только когда WS-канал реально закрыт.
            // Idle с открытым WS (например, после skill-сессии, пока сервер
            // не закрыл коннект) — не повод открывать второй сокет: сервер
            // сам доставит напоминание по WS, а HTTP падал с ENFILE.
            bool can_poll = idle && !Application::GetInstance().IsAudioChannelOpen();
            if (can_poll && !prev_idle) polled_once = false;
            prev_idle = can_poll;
            if (can_poll) {
                std::string act, id;
                if (LcdUiTakeTaskAction(act, id)) {
                    std::string req = "{\"action\":\"" + act + "\",\"id\":\"" + id + "\"";
                    if (act == "done") req += ",\"done\":true";
                    req += "}";
                    std::string rbody;
                    int rstatus = 0;
                    if (!TasksHttp("POST", "/device/tasks", req, rbody, rstatus) ||
                        rstatus != 200) {
                        ESP_LOGW(TAG, "tasks action failed: %s status=%d",
                                 act.c_str(), rstatus);
                    }
                    polled_once = false;
                    last_poll_ms = now_ms;
                }
                bool refresh = LcdUiTakeTasksRefresh();
                if (!polled_once || refresh || (now_ms - last_poll_ms) >= 15000) {
                    polled_once = true;
                    last_poll_ms = now_ms;
                    TasksPollOnce();
                }
            }
        } else {
            polled_once = false;
            prev_idle = false;
            LcdUiSetAlarmActive(false);
        }
        vTaskDelay(pdMS_TO_TICKS(connected ? 1000 : 200));
    }
}

void FaceWeb::Start() {
    xTaskCreatePinnedToCore(StartTask, "faceweb", 8192, this, 4, nullptr, 0);
}
