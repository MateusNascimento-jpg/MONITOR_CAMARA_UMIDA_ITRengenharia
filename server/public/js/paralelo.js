// Paralelo: os cartões de medida da Visão geral, de todos os sensores na mesma tela.
import { $, h, icone } from './dom.js';
import { Proveta } from './regua.js';
import { pintarMedida, pintarExtremos } from './visao.js';
import { SENSORES, MEDIDA, DIA, MIN, normalizar, duracao } from './regras.js';

const CHAVES = ['temp', 'umid'];

function medida(k) {
  const num = h('span', { class: 'num' }), nivel = h('p'), tubo = h('div');
  const item = (q, nome) => h('li', {}, icone(q), h('span', {}, nome), h('strong', {}, '–'), h('small'));
  const itens = { min: item('min', 'Mínima'), max: item('max', 'Máxima') };
  const el = h('div', { class: `medida serie-${k}` },
    h('div', { class: 'medida-lado' },
      h('header', {}, icone(k), h('h3', {}, MEDIDA[k].nome)),
      h('p', { class: 'valor' }, num, h('em', {}, MEDIDA[k].unidade)),
      nivel,
      h('ul', { class: 'mm' }, itens.min, itens.max)),
    tubo);
  return { el, num, nivel, itens, prov: new Proveta(tubo, k) };
}

export function criarParalelo({ apis, agora }) {
  const pagina = $('#paralelo');
  const cartoes = SENSORES.map(({ id, nome }) => {
    const medidas = Object.fromEntries(CHAVES.map((k) => [k, medida(k)])), nota = h('p', { class: 'nota' });
    const el = h('article', { class: 'cartao par' }, h('header', {}, h('h2', {}, nome), nota), ...CHAVES.map((k) => medidas[k].el));
    return { id, el, nota, medidas, chave: '' };
  });
  pagina.append(...cartoes.map((c) => c.el));
  let atuais = null;

  // Mínima e máxima das últimas 24 horas: só com a página aberta e quando há leitura nova
  function buscar() {
    if (pagina.hidden || !atuais) return;
    for (const c of cartoes) {
      const { leitura } = atuais[c.id], ate = agora();
      if (!leitura) continue;
      const chave = `${leitura.medido_em}|${Math.floor(ate / (5 * MIN))}`;
      if (chave === c.chave) continue;
      c.chave = chave;
      apis[c.id].historico(ate - DIA, ate).then((r) => {
        if (c.chave !== chave) return;
        const serie = normalizar(r);
        for (const k of CHAVES) pintarExtremos(k, c.medidas[k].itens, serie);
      }).catch(() => { if (c.chave === chave) c.chave = ''; }); // tenta na próxima resposta
    }
  }

  return {
    abrir: buscar,
    receber(novas, forcar) {
      atuais = novas;
      if (forcar) for (const c of cartoes) c.chave = '';
      buscar();
    },
    pintar(sensores) {
      sensores.forEach(({ sit: { estado, leitura, idade, novo }, lim }, i) => {
        const { el, nota, medidas } = cartoes[i], velho = estado === 'sem_dados';
        el.hidden = !!novo; // a placa entra sozinha quando mandar a primeira leitura
        el.classList.toggle('velho', velho);
        nota.textContent = velho && leitura ? `Última leitura há ${duracao(idade)}` : 'Últimas 24 horas';
        for (const k of CHAVES) pintarMedida(k, medidas[k], leitura, lim, velho);
      });
    },
  };
}
