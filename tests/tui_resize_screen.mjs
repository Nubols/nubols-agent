const { Terminal } = await import(process.argv[2]);
import readline from 'node:readline';
const term = new Terminal({cols:100, rows:30, scrollback:10000, allowProposedApi:true});
const rl = readline.createInterface({input:process.stdin});
for await (const line of rl) {
  const cmd = JSON.parse(line);
  if (cmd.text !== undefined) await new Promise(resolve => term.write(cmd.text, resolve));
  if (cmd.cols) term.resize(cmd.cols, cmd.rows || 30);
  const buffer = term.buffer.active;
  const lines = [];
  for(let i=0;i<buffer.length;i++) {
    const row = buffer.getLine(i);
    const text = row.translateToString(true);
    const line = {text, wrapped:row.isWrapped};
    if (cmd.styles) {
      line.styles = [];
      let previous;
      for (let x = 0; x < row.length; ++x) {
        const c = row.getCell(x);
        const style = [c.getFgColorMode(), c.getFgColor(), c.getBgColorMode(), c.getBgColor(),
                       c.isBold(), c.isDim(), c.isItalic(), c.isUnderline(), c.isInverse(),
                       c.isBlink(), c.isInvisible(), c.isStrikethrough()];
        const key = style.join(',');
        if (key !== previous) line.styles.push([x, key]);
        previous = key;
      }
    }
    lines.push(line);
  }
  process.stdout.write(JSON.stringify({lines, alternate:buffer.type === 'alternate', x:buffer.cursorX, y:buffer.cursorY, base:buffer.baseY})+'\n');
}
