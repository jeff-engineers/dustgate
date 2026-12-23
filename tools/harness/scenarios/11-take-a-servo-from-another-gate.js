// One gate's servo is given to another (2026-12-23: Add a servo, "use one that another gate has now"). The gate that lost it
// stays on the layout with no servo, says so, and never stops the rest of the shop.
'use strict';
const { jeffsShop, BOARDS } = require('./_shop');
const { clone, el } = require('./_edit');
const { takeServo } = require('../../../shared/device-model/shop-edit');

module.exports = {
  title: '11 Give the manifold\'s servo to the miter saw valve',
  async run(ctx) {
    const { bench } = ctx;
    await jeffsShop(ctx);
    const board = bench.nodes[BOARDS.bus];
    const manifold = ctx.doc.systems.flatMap((s) => s.elements).find((e) => e.kind === 'servoManifold').id;
    const n = el(ctx.doc, manifold).servo.bus;
    await ctx.step('take it, and set the miter valve up again', () => {
      const d = clone(ctx.doc);
      takeServo(d, 'miter', n);
      el(d, 'miter').servo.referenceAngle = 180;
      return ctx.save(d);
    });
    board.sets.length = 0;
    await ctx.step('switch on the miter saw', async () => { bench.power('miterSaw', 600); await bench.until(() => board.gateAt.miter === 'open' && bench.plugs.collector.on); });
    ctx.expect(board.gateAt.miter === 'open' && board.sets.some((x) => x.selectorId === 'miter' && x.bus === n), 'the miter valve opens on the servo it was given');
    ctx.expect(!board.sets.some((x) => x.selectorId === manifold), 'nothing is sent for the gate that lost its servo');
    await ctx.step('switch it off', async () => { bench.power('miterSaw', 0); await bench.until(() => !bench.plugs.collector.on, 15000); });
    const texts = ((await bench.problems()).problems || []).map((p) => p.text);
    ctx.expect(texts.length === 0 || texts.every((t) => /it has no servo/.test(t)), `anything said is that the manifold has no servo: ${texts.join(' | ')}`);
  },
};
