// Ponto de entrada: consulta a API, navega entre as páginas e cuida do alarme.
import { $, $$, h, icone, segmentado } from './dom.js';
import { Malha } from './malha.js';
import { criarVisao } from './visao.js';
import { criarParalelo } from './paralelo.js';
import { criarHistorico } from './historico.js';
import { criarConfig } from './config.js';
import { abrir } from './abertura.js';
import * as alarme from './alarme.js';
import { SENSORES, NOME, MEDIDA, alarmes, fraseAlarmes, situacao, hora, seg, semana, n1 } from './regras.js';

async function pedir(url, opcoes) {
  const r = await fetch(url, { cache: 'no-store', signal: AbortSignal.timeout(12000), ...opcoes });
  const corpo = await r.json().catch(() => ({}));
  if (!r.ok || !corpo.ok) throw Object.assign(new Error(corpo.erro || `erro ${r.status}`), { status: r.status });
  return corpo;
}
const iso = (t) => encodeURIComponent(new Date(t).toISOString());
const servidor = (id) => ({
  atual: () => pedir(`/api/atual?device_id=${id}`),
  historico: (de, ate) => pedir(`/api/historico?device_id=${id}&de=${iso(de)}&ate=${iso(ate)}`),
  csv: (de, ate) => `/api/historico.xlsx?device_id=${id}&de=${iso(de)}&ate=${iso(ate)}`,
  salvar: async (limites, token) => (await pedir('/api/limites', {
    method: 'PUT',
    headers: { 'content-type': 'application/json', 'x-admin-token': token },
    body: JSON.stringify({ device_id: id, limites }),
  })).limites,
});

const busca = new URLSearchParams(location.search);
const demo = busca.has('demo') ? await import('./demo.js') : null;
const apis = Object.fromEntries(SENSORES.map(({ id }) => [id, (demo ? demo.criar : servidor)(id)]));
let sensor = apis[busca.get('sensor')] ? busca.get('sensor') : SENSORES[0].id; // ?sensor=camara-02 abre direto na aba
const api = () => apis[sensor];

// ---- Estado da página ------------------------------------------------------

let atuais = null, desvioRelogio = 0; // `atuais`: a última resposta de cada sensor
let pedido = 0, aplicado = 0; // consultas se cruzam: só vale a resposta mais nova
let revelado = false; // a abertura segura a primeira pintura para as animações não tocarem escondidas
const conexao = { servidorOk: true, falhaDesde: null };
const agora = () => Date.now() + desvioRelogio;

const malha = new Malha($('#malha'));
const visao = criarVisao({ api, malha, agora });
const paralelo = criarParalelo({ apis, agora });
const historico = criarHistorico({ api, agora });
const config = criarConfig({ api, aoSalvar: () => consultar(true) });

let primeira;
const pronto = new Promise((r) => { primeira = r; });

function distribuir(forcar) {
  const atual = atuais[sensor];
  visao.receber(atual, forcar);
  historico.receber(atual, forcar);
  config.receber(atual);
  paralelo.receber(atuais, forcar);
}

async function consultar(forcar) {
  const meu = ++pedido;
  try {
    const resp = await Promise.all(SENSORES.map(async ({ id }) => [id, await apis[id].atual()]));
    if (meu < aplicado) return;
    aplicado = meu;
    atuais = Object.fromEntries(resp);
    desvioRelogio = Date.parse(atuais[sensor].agora) - Date.now();
    conexao.servidorOk = true;
    conexao.falhaDesde = null;
    if (revelado) distribuir(forcar);
    const pino = $('#conexao');
    pino.classList.remove('pulso');
    pino.offsetWidth;
    pino.classList.add('pulso');
  } catch {
    if (meu < aplicado) return;
    aplicado = meu;
    if (conexao.servidorOk) conexao.falhaDesde = agora();
    conexao.servidorOk = false;
  }
  pintar();
  primeira();
}

// ---- Pintura ---------------------------------------------------------------

function texto(el, t) { if (el.textContent !== t) el.textContent = t; }

function relogio() {
  const t = agora();
  texto($('#relogio-hm'), hora(t));
  texto($('#relogio-s'), seg(t));
  texto($('#relogio-dia'), semana(t));
}

function pintar() {
  if (!revelado || (!atuais && conexao.servidorOk)) return; // ainda carregando
  const sensores = SENSORES.map(({ id, nome }) => {
    const atual = atuais && atuais[id];
    return { id, nome, sit: situacao(atual, agora()), lim: atual && atual.limites };
  });
  const aberto = sensores.find((x) => x.id === sensor), { sit } = aberto;
  visao.pintar(sit, aberto.lim);
  paralelo.pintar(sensores);

  // O alarme é da câmara inteira: vale para qualquer sensor, não só o da aba aberta
  const emAlarme = alarmes(sensores), [pior] = emAlarme;
  pintarAbas(sensores, emAlarme);
  document.documentElement.dataset.estado = pior ? pior.sit.estado : '';
  alarme.definir(emAlarme.map((x) => `${x.id}:${x.sit.estado}`));
  const faixa = $('#faixa-alarme');
  if (pior) {
    texto($('#alarme-texto'), fraseAlarmes(emAlarme, conexao));
    if (faixa.dataset.estado !== pior.sit.estado) {
      faixa.dataset.estado = pior.sit.estado;
      $('#alarme-icone').replaceChildren(icone(pior.sit.estado));
    }
  }
  faixa.classList.toggle('ativa', !!pior);
  faixa.inert = !pior;

  const pino = $('#conexao');
  if (pino.dataset.ok !== String(conexao.servidorOk)) {
    pino.dataset.ok = String(conexao.servidorOk);
    pino.replaceChildren(icone(conexao.servidorOk ? 'vivo' : 'caiu'), h('span', {}, conexao.servidorOk ? 'Ao vivo' : 'Servidor inacessível'));
  }
  document.title = `${pior ? `${NOME[pior.sit.estado].toUpperCase()} · ${pior.nome}` : `${sit.leitura ? `${valores(sit.leitura)} · ` : ''}${aberto.nome}`} · Câmara úmida`;
}

const valores = (l) => `${n1(l.temp)} ${MEDIDA.temp.unidade} · ${n1(l.umid)} ${MEDIDA.umid.unidade}`;

// ---- Abas dos sensores -----------------------------------------------------

const abas = SENSORES.map(({ id, nome }) => h('button', { type: 'button', 'data-valor': id },
  h('i', { class: 'aba-estado' }), h('b', {}, nome), h('span', { class: 'lido' }), h('small')));
$('#sensores').append(...abas);

function pintarAbas(sensores, emAlarme) {
  sensores.forEach((x, i) => {
    const aba = abas[i], { estado, leitura, novo } = x.sit, parado = estado === 'sem_dados';
    const marca = $('.aba-estado', aba);
    if (aba.dataset.estado !== estado) {
      aba.dataset.estado = estado;
      marca.className = `aba-estado e-${estado}`;
      marca.replaceChildren(icone(estado));
    }
    aba.classList.toggle('alarmando', emAlarme.includes(x));
    texto($('.lido', aba), parado ? '' : NOME[estado]);
    texto($('small', aba), novo ? 'Aguardando' : parado ? NOME.sem_dados : valores(leitura));
  });
}

segmentado($('#sensores'), (id) => {
  if (id === sensor) return;
  sensor = id;
  const url = new URL(location);
  url.searchParams.set('sensor', id);
  history.replaceState(null, '', url); // recarregar ou compartilhar o link mantém a aba
  config.trocar();
  for (const p of ['visao', 'historico']) $(`#${p}`).classList.add('trocando');
  if (atuais) distribuir(true);
  marcarCenario();
  pintar();
})(sensor);

// ---- Som -------------------------------------------------------------------

const botaoSom = $('#som'), botaoSilenciar = $('#silenciar');
let somAntes;
function pintarSom() {
  const ligado = alarme.ativo(), calado = alarme.estaSilenciado();
  const chave = `${ligado}${calado}`;
  if (chave === somAntes) return;
  somAntes = chave;
  botaoSom.hidden = ligado;
  $('#som-ok').hidden = !ligado;
  botaoSilenciar.hidden = !ligado;
  botaoSilenciar.disabled = calado;
  botaoSilenciar.replaceChildren(icone(calado ? 'mudo' : 'silenciar'), h('span', {}, calado ? 'Alarme silenciado' : 'Silenciar alarme'));
}
alarme.aoMudar(pintarSom);
botaoSom.addEventListener('click', () => alarme.ativar());
botaoSilenciar.addEventListener('click', () => alarme.silenciar());
alarme.retomar();
pintarSom();

// ---- Navegação -------------------------------------------------------------

const PAGINAS = ['visao', 'paralelo', 'historico', 'config'];
function navegar() {
  const id = PAGINAS.includes(location.hash.slice(1)) ? location.hash.slice(1) : 'visao';
  for (const p of PAGINAS) $(`#${p}`).hidden = p !== id;
  $('#sensores').hidden = id === 'paralelo'; // lá todos aparecem juntos
  $$('#trilho a').forEach((a, i) => {
    const sim = a.hash === `#${id}`;
    if (sim) { a.setAttribute('aria-current', 'page'); $('#trilho').style.setProperty('--pos', i); } else a.removeAttribute('aria-current');
  });
  if (id === 'historico') historico.abrir();
  if (id === 'paralelo') paralelo.abrir();
  scrollTo(0, 0);
}
addEventListener('hashchange', navegar);
navegar();

// Menu retraído: cada computador guarda a própria escolha
const botaoRetrair = $('#retrair');
function retrair(sim) {
  document.documentElement.toggleAttribute('data-menu-retraido', sim);
  $('span', botaoRetrair).textContent = sim ? 'Mostrar menu' : 'Retrair';
  botaoRetrair.title = sim ? 'Mostrar menu' : '';
}
botaoRetrair.addEventListener('click', () => {
  const sim = !document.documentElement.hasAttribute('data-menu-retraido');
  retrair(sim);
  try { localStorage.setItem('menu-retraido', sim ? '1' : '0'); } catch { /* navegação privada */ }
});
try { retrair(localStorage.getItem('menu-retraido') === '1'); } catch { /* navegação privada */ }

// ---- Demonstração ----------------------------------------------------------

let marcarCenario = () => {};
if (demo) {
  const caixa = $('#demo');
  caixa.hidden = false;
  const grupo = h('div', { class: 'seg vertical', role: 'group', 'aria-label': 'Cenário da demonstração' },
    ...demo.cenarios.map((c) => h('button', { type: 'button', 'data-valor': c }, NOME[c])));
  caixa.append(grupo);
  const marcar = segmentado(grupo, (c) => { api().escolher(c); consultar(true); });
  marcarCenario = () => marcar(api().cenario);
  // ?demo=alerta abre direto no cenário
  if (demo.cenarios.includes(busca.get('demo'))) api().escolher(busca.get('demo'));
  marcarCenario();
}

// ---- Início ----------------------------------------------------------------

relogio();
setInterval(() => { relogio(); pintar(); }, 1000);
setInterval(() => consultar(false), 30e3);
document.addEventListener('visibilitychange', () => { if (!document.hidden) consultar(false); });

const fontes = document.fonts.ready;
abrir(Promise.all([pronto, fontes]), malha, () => {
  revelado = true;
  pintar();
  if (atuais) distribuir(true);
});
consultar(true);
