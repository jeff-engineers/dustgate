// Setting up a serial gate (2026-12-23): its servo is given its middle where the pointer lines up, the layout keeps the
// number the servo kept, and every move carries it. Lined up but not saved, or its servo swapped, the gate must not be
// sent to an angle that now means somewhere else: it stays put, and the app says to line it up again.
'use strict';
const { jeffsShop, BOARDS } = require('./_shop');
const { clone, el } = require('./_edit');

module.exports = {
  title: '10 Line up the miter saw valve, and swap its servo later',
  async run(ctx) {
    const { bench } = ctx;
    await jeffsShop(ctx);
    const board = bench.nodes[BOARDS.bus];
    const lineUp = async () => {
      // The gates may still be closing from the save: the brain says "a gate is moving - try again in a moment", so do.
      let r;
      await bench.until(async () => { r = await bench.request('POST', '/api/servo/op', { controllerId: BOARDS.bus, op: 'centre', bus: 2 }); return r.status !== 409; });
      const { seq } = JSON.parse(r.text);
      let reply = null;
      await bench.until(async () => { const a = await bench.get(`/api/servo/reply?controllerId=${BOARDS.bus}&seq=${seq}`); reply = a.done ? a.reply : null; return !!reply; });
      return reply;
    };
    const saveMiddle = (centre) => { const d = clone(ctx.doc); Object.assign(el(d, 'miter').servo, { centre, referenceAngle: 180 }); return ctx.save(d); };
    const refused = () => board.refused.filter((x) => x.selectorId === 'miter').length;
    const says = async () => ((await bench.problems()).problems || []).some((p) => /line its pointer up again/.test(p.text));

    const first = await lineUp();
    ctx.expect(first?.ok && Number.isInteger(first.centre), 'the board sets the middle and says what the servo kept');
    ctx.allowRefused(['miter']);
    await ctx.step('switch on the miter saw before saving', async () => { bench.power('miterSaw', 600); await bench.until(() => refused() > 0); });
    ctx.expect(refused() > 0 && board.gateAt.miter !== 'open', 'the gate is not sent to an angle from before');
    ctx.expect(await bench.until(says), 'the app says to line it up again');
    await ctx.step('switch it off', async () => { bench.power('miterSaw', 0); await bench.until(() => !bench.plugs.collector.on, 15000); });
    ctx.allowRefused([]);
    board.refused.length = 0;   // from here on, a refusal is a fault: the saved middle is the servo's
    await ctx.step('save the setup', () => saveMiddle(first.centre));
    await ctx.step('switch on the miter saw', async () => { bench.power('miterSaw', 600); await bench.until(() => board.gateAt.miter === 'open' && bench.plugs.collector.on); });
    ctx.expect(board.gateAt.miter === 'open' && board.at.bus2 === 180, 'the valve opens where the pointer was lined up');
    await ctx.step('switch it off', async () => { bench.power('miterSaw', 0); await bench.until(() => !bench.plugs.collector.on, 15000); });
    ctx.expect(!(await says()), 'nothing is left said about it');

    board.middle[2] = 0;   // a new servo, given the old one's number
    const before = refused();
    ctx.allowRefused(['miter']);
    await ctx.step('swap its servo, and move the shop on to another tool and back', async () => {
      await bench.manual('saw', true); await ctx.sleep(1500); await bench.manual('saw', false);
      bench.power('miterSaw', 600); await bench.until(() => refused() > before, 8000);
    });
    ctx.expect(refused() > before || board.gateAt.miter === 'open', 'a swapped servo is not driven on the old numbers');
    await ctx.step('switch it off', async () => { bench.power('miterSaw', 0); await bench.until(() => !bench.plugs.collector.on, 15000); });
  },
};
