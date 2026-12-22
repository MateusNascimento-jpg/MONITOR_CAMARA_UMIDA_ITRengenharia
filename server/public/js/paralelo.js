// Paralelo: temperatura e umidade de todos os sensores na mesma tela.
import { $, h, icone, rolar } from './dom.js';
import { SENSORES, MEDIDA, n1, duracao } from './regras.js';

const CHAVES = ['temp', 'umid'];
const bloco = (k) => h('div', { class: `serie-${k}` },
  h('h3', {}, icone(k), h('span', {}, MEDIDA[k].nome)),
  h('p', { class: 'valor' }, h('span', { class: 'num' }), h('em', {}, MEDIDA[k].unidade)));

export function criarParalelo() {
  const cartoes = SENSORES.map(({ nome }) => h('article', { class: 'cartao par' },
    h('header', {}, h('h2', {}, nome), h('p', { class: 'nota' })), ...CHAVES.map(bloco)));
  $('#paralelo').append(...cartoes);

  return {
    pintar(sensores) {
      sensores.forEach(({ sit: { estado, leitura, idade, novo } }, i) => {
        const cartao = cartoes[i], velho = estado === 'sem_dados';
        cartao.hidden = !!novo; // a placa entra sozinha quando mandar a primeira leitura
        cartao.classList.toggle('velho', velho);
        // Valor parado nunca passa por valor de agora
        $('.nota', cartao).textContent = !velho ? '' : leitura ? `Última leitura há ${duracao(idade)}` : 'Sem dados';
        for (const k of CHAVES) {
          const num = $(`.serie-${k} .num`, cartao);
          if (leitura) rolar(num, n1(leitura[k]), `${n1(leitura[k])} ${MEDIDA[k].unidade}`);
          else num.textContent = '–';
        }
      });
    },
  };
}
