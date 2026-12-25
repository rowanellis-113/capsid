// workerlet node:module, node:net (pure IP), node:os, node:tty, node:console,
// and node:constants implementations (PROTO-ISO-01).

export function createMiscModules(P, native, globalsState) {
  const {
    TypeError: TypeErrorCtor,
    objectFreeze,
    arraySlice,
    stringSplit,
    stringIndexOf,
    stringStartsWith,
    stringCharCodeAt,
    regexpTest,
    createNodeError,
    console: globalConsole,
  } = P;

  // ---- node:module ----
  const builtinModules = objectFreeze(native.listBuiltinModules());

  function isBuiltin(moduleName) {
    if (typeof moduleName !== 'string') return false;
    return native.isBuiltinModule(moduleName);
  }

  function createRequire(_filename) {
    function require(id) {
      if (typeof id !== 'string' || id.length === 0) {
        throw createNodeError(
          'ERR_INVALID_ARG_TYPE',
          'The "id" argument must be a non-empty string.',
          TypeErrorCtor,
        );
      }
      const mod = native.getBuiltinModule(id);
      if (mod !== undefined) {
        return globalsState.selectPublicBuiltinExport(id, mod);
      }
      if (native.isBuiltinModule(id) || stringStartsWith(id, 'node:')) {
        const canonical = stringStartsWith(id, 'node:') ? id : `node:${id}`;
        throw createNodeError(
          'ERR_UNSUPPORTED_NODE_MODULE',
          `Node.js built-in module is not supported in workerlet: ${canonical}`,
        );
      }
      throw createNodeError(
        'ERR_MODULE_NOT_FOUND',
        `Cannot find module '${id}' (filesystem require is unavailable in workerlet)`,
      );
    }
    require.resolve = function resolve(id) {
      if (typeof id === 'string') {
        if (native.getBuiltinModule(id) !== undefined) return id;
        if (native.isBuiltinModule(id) || stringStartsWith(id, 'node:')) {
          const canonical = stringStartsWith(id, 'node:') ? id : `node:${id}`;
          throw createNodeError(
            'ERR_UNSUPPORTED_NODE_MODULE',
            `Node.js built-in module is not supported in workerlet: ${canonical}`,
          );
        }
      }
      throw createNodeError('ERR_MODULE_NOT_FOUND', `Cannot resolve module '${id}'`);
    };
    require.cache = { __proto__: null };
    require.extensions = { __proto__: null };
    require.main = undefined;
    return require;
  }

  function Module(id = '', parent = null) {
    this.id = id;
    this.path = '/';
    this.exports = {};
    this.parent = parent;
    this.filename = null;
    this.loaded = false;
    this.children = [];
    this.paths = [];
  }
  Module.Module = Module;
  Module.builtinModules = builtinModules;
  Module.isBuiltin = isBuiltin;
  Module.createRequire = createRequire;
  const moduleModule = {
    default: Module,
    Module,
    builtinModules,
    isBuiltin,
    createRequire,
  };

  // ---- node:net (pure IP validators; sockets fail-closed) ----
  function isIPv4(input) {
    if (typeof input !== 'string' || input.length < 7 || input.length > 15) return false;
    const parts = stringSplit(input, '.');
    if (parts.length !== 4) return false;
    for (let i = 0; i < 4; i++) {
      const part = parts[i];
      if (part.length === 0 || part.length > 3) return false;
      if (part.length > 1 && stringCharCodeAt(part, 0) === 48) return false;
      let val = 0;
      for (let j = 0; j < part.length; j++) {
        const cc = stringCharCodeAt(part, j);
        if (cc < 48 || cc > 57) return false;
        val = val * 10 + (cc - 48);
      }
      if (val > 255) return false;
    }
    return true;
  }

  function isHexGroup(s) {
    if (s.length < 1 || s.length > 4) return false;
    for (let i = 0; i < s.length; i++) {
      const cc = stringCharCodeAt(s, i);
      const ok = (cc >= 48 && cc <= 57) || (cc >= 65 && cc <= 70) || (cc >= 97 && cc <= 102);
      if (!ok) return false;
    }
    return true;
  }

  function isIPv6(input) {
    if (typeof input !== 'string' || input.length < 2) return false;
    const zoneIdx = stringIndexOf(input, '%');
    if (zoneIdx >= 0) {
      if (zoneIdx === input.length - 1 || stringIndexOf(input, '%', zoneIdx + 1) !== -1) {
        return false;
      }
    }
    const addr = zoneIdx >= 0 ? P.stringSlice(input, 0, zoneIdx) : input;
    const doubleColon = stringIndexOf(addr, '::');
    if (doubleColon !== -1 && stringIndexOf(addr, '::', doubleColon + 2) !== -1) return false;
    const halves = doubleColon !== -1 ? stringSplit(addr, '::') : [addr];
    const left = halves[0].length > 0 ? stringSplit(halves[0], ':') : [];
    const right = halves.length === 2 && halves[1].length > 0 ? stringSplit(halves[1], ':') : [];
    let groups = 0;
    for (let i = 0; i < left.length; i++) {
      if (i === left.length - 1 && right.length === 0 && stringIndexOf(left[i], '.') !== -1) {
        if (!isIPv4(left[i])) return false;
        groups += 2;
      } else {
        if (!isHexGroup(left[i])) return false;
        groups += 1;
      }
    }
    for (let i = 0; i < right.length; i++) {
      if (i === right.length - 1 && stringIndexOf(right[i], '.') !== -1) {
        if (!isIPv4(right[i])) return false;
        groups += 2;
      } else {
        if (!isHexGroup(right[i])) return false;
        groups += 1;
      }
    }
    return doubleColon !== -1 ? groups < 8 : groups === 8;
  }

  function isIP(input) {
    if (isIPv4(input)) return 4;
    if (isIPv6(input)) return 6;
    return 0;
  }

  function notImplementedNet(name) {
    return function unsupportedNet() {
      throw createNodeError(
        'ERR_METHOD_NOT_IMPLEMENTED',
        `net.${name} is not implemented in workerlet v0.7.1`,
      );
    };
  }

  const netModule = {
    isIP,
    isIPv4,
    isIPv6,
    Socket: notImplementedNet('Socket'),
    Server: notImplementedNet('Server'),
    connect: notImplementedNet('connect'),
    createConnection: notImplementedNet('createConnection'),
    createServer: notImplementedNet('createServer'),
    BlockList: notImplementedNet('BlockList'),
    SocketAddress: notImplementedNet('SocketAddress'),
  };
  netModule.default = netModule;

  // ---- node:os (deterministic virtual constants; host introspection fail-closed) ----
  function unsupportedOs(name) {
    return function unsupportedOsFn() {
      throw createNodeError(
        'ERR_UNSUPPORTED_OPERATION',
        `os.${name}() is not supported in workerlet`,
      );
    };
  }

  const osConstants = objectFreeze({
    signals: objectFreeze({ SIGINT: 2, SIGTERM: 15, SIGKILL: 9 }),
    errno: objectFreeze({
      EACCES: 13,
      EADDRINUSE: 98,
      ECONNREFUSED: 111,
      ECONNRESET: 104,
      ENOENT: 2,
      ETIMEDOUT: 110,
    }),
  });

  const osModule = {
    EOL: '\n',
    devNull: '/dev/null',
    platform: () => 'linux',
    type: () => 'Linux',
    arch: () => native.arch || 'x64',
    endianness: () => 'LE',
    tmpdir: () => '/tmp',
    cpus: () => [],
    uptime: () => P.performance.now() / 1000,
    constants: osConstants,
    homedir: unsupportedOs('homedir'),
    userInfo: unsupportedOs('userInfo'),
    networkInterfaces: unsupportedOs('networkInterfaces'),
    hostname: unsupportedOs('hostname'),
    totalmem: unsupportedOs('totalmem'),
    freemem: unsupportedOs('freemem'),
    loadavg: unsupportedOs('loadavg'),
  };
  osModule.default = osModule;

  // ---- node:tty ----
  const ttyModule = {
    isatty: () => false,
    ReadStream: function ReadStream() {
      throw createNodeError(
        'ERR_UNSUPPORTED_OPERATION',
        'tty.ReadStream is not supported in workerlet',
      );
    },
    WriteStream: function WriteStream() {
      throw createNodeError(
        'ERR_UNSUPPORTED_OPERATION',
        'tty.WriteStream is not supported in workerlet',
      );
    },
  };
  ttyModule.default = ttyModule;

  // ---- node:console ----
  class Console {
    constructor(stdout, stderr) {
      this._stdout = stdout;
      this._stderr = stderr || stdout;
    }
    log(...args) {
      globalConsole.log(...args);
    }
    info(...args) {
      globalConsole.info(...args);
    }
    warn(...args) {
      globalConsole.warn(...args);
    }
    error(...args) {
      globalConsole.error(...args);
    }
    debug(...args) {
      globalConsole.debug(...args);
    }
    trace(...args) {
      globalConsole.trace(...args);
    }
    assert(cond, ...args) {
      globalConsole.assert(cond, ...args);
    }
  }
  const consoleModule = {
    Console,
    log: (...a) => globalConsole.log(...a),
    info: (...a) => globalConsole.info(...a),
    warn: (...a) => globalConsole.warn(...a),
    error: (...a) => globalConsole.error(...a),
    debug: (...a) => globalConsole.debug(...a),
    trace: (...a) => globalConsole.trace(...a),
    assert: (c, ...a) => globalConsole.assert(c, ...a),
    dir: (...a) => globalConsole.dir(...a),
    time: (...a) => globalConsole.time(...a),
    timeEnd: (...a) => globalConsole.timeEnd(...a),
  };
  consoleModule.default = consoleModule;

  // ---- node:constants ----
  const constantsModule = objectFreeze({
    ...osConstants.errno,
    ...osConstants.signals,
    RSA_PKCS1_PADDING: 1,
    RSA_NO_PADDING: 3,
    RSA_PKCS1_OAEP_PADDING: 4,
    RSA_PKCS1_PSS_PADDING: 6,
    RSA_PSS_SALTLEN_DIGEST: -1,
    RSA_PSS_SALTLEN_MAX_SIGN: -2,
    RSA_PSS_SALTLEN_AUTO: -2,
    default: undefined,
  });
  const constantsExport = { ...constantsModule, default: constantsModule };

  return {
    moduleModule,
    netModule,
    osModule,
    ttyModule,
    consoleModule,
    constantsModule: constantsExport,
  };
}
