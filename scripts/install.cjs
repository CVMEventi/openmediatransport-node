const { execSync } = require('child_process');
const fs = require('fs');
const path = require('path');
const {arch} = require("node:os");

const supported = ['darwin', 'win32', 'linux'];

if (!supported.includes(process.platform)) {
  console.log(
    `openmediatransport: skipping native build — ` +
    `platform "${process.platform}" is not supported (supported: macOS, Windows, Linux).`
  );
  process.exit(0);
}

try {
  execSync('node-gyp rebuild', { stdio: 'inherit' });
} catch {
  process.exit(1);
}

const libDir = path.join(__dirname, '..', 'lib');

function clearLibDirs(prefix) {
  for (const entry of fs.readdirSync(libDir)) {
    if (!entry.startsWith(prefix)) continue;
    const dir = path.join(libDir, entry);
    for (const file of fs.readdirSync(dir)) {
      fs.rmSync(path.join(dir, file));
    }
  }
}

// Remove Windows import libraries (.lib) on non-Windows platforms.
// They are only needed by the MSVC linker at build time and are not valid
// ELF binaries — Linux packaging tools (e.g. RPM strip) fail on them.
if (process.platform !== 'win32') clearLibDirs('win-');
if (process.platform !== 'darwin') clearLibDirs('macos');
if (process.platform !== 'linux') {
  clearLibDirs('linux-');
} else {
  clearLibDirs(process.arch === 'x64' ? 'linux-arm64' : 'linux-x64');
}