import fs from 'node:fs';

const [inputPath, outputPath] = process.argv.slice(2);

if (!inputPath || !outputPath) {
  throw new Error('usage: wrap-realm-source.mjs INPUT OUTPUT');
}

const body = fs.readFileSync(inputPath, 'utf8');
fs.writeFileSync(outputPath, `globalThis.__wptStartRealm = () => {\n${body}\n};\n`);
