// Validates glTF files with the Khronos glTF Validator and prints every issue.
//
// One-time setup (installs into tools/node_modules, which git ignores):
//     cd tools && npm install --no-save gltf-validator@2.0.0-dev.3.10
// Usage:
//     node tools/validate_gltf.js assets/gltf/test_scene.gltf assets/gltf/test_scene.glb ...
// Exit code 1 if any file has errors. Warnings are expected for the generated
// asset: its cutout quad, double-sided quad and mirrored cube deliberately have
// no tangents, to test the loader's computed tangents.
const validator = require('gltf-validator');
const fs = require('fs');
const path = require('path');
(async () => {
  let worst = 0;
  for (const file of process.argv.slice(2)) {
    const bytes = new Uint8Array(fs.readFileSync(file));
    const report = await validator.validateBytes(bytes, {
      uri: path.basename(file),
      maxIssues: 100,
      externalResourceFunction: (uri) =>
        new Promise((resolve, reject) => {
          try { resolve(new Uint8Array(fs.readFileSync(path.join(path.dirname(file), decodeURIComponent(uri))))); }
          catch (e) { reject(e.toString()); }
        }),
    });
    const i = report.issues;
    console.log(`${file}: ${i.numErrors} errors, ${i.numWarnings} warnings, ${i.numInfos} infos, ${i.numHints} hints`);
    for (const m of i.messages) console.log(`  [${['error','warning','info','hint'][m.severity]}] ${m.code} ${m.pointer || ''}: ${m.message}`);
    worst = Math.max(worst, i.numErrors);
  }
  process.exit(worst ? 1 : 0);
})();
