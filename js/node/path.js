// workerlet node:path implementation (PATH-ISO-01 & PROTO-ISO-01).
//
// Security/determinism invariant PATH-ISO-01:
// - Across Linux, macOS, and Windows, node:path default and named exports
//   ALWAYS bind to POSIX semantics with virtual cwd "/".
// - Pure-algorithmic path.posix and path.win32 are both exported.

export function createPathModules(P) {
  const {
    TypeError: TypeErrorCtor,
    stringCharCodeAt,
    stringSlice,
    stringSplit,
    stringIndexOf,
    stringLastIndexOf,
    stringStartsWith,
    stringEndsWith,
    stringToLowerCase,
    arrayJoin,
    createNodeError,
  } = P;

  function assertPath(p) {
    if (typeof p !== 'string') {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        `The "path" argument must be of type string. Received ${typeof p}`,
        TypeErrorCtor,
      );
    }
  }

  function isPosixSep(c) {
    return c === 47; // '/'
  }

  function isWinSep(c) {
    return c === 47 || c === 92; // '/' or '\\'
  }

  function isWindowsDeviceRoot(c) {
    return (c >= 65 && c <= 90) || (c >= 97 && c <= 122);
  }

  function normalizeString(path, allowAboveRoot, sep, isSep) {
    let res = '';
    let lastSegmentLength = 0;
    let lastSlash = -1;
    let dots = 0;
    let code = 0;
    for (let i = 0; i <= path.length; ++i) {
      if (i < path.length) code = stringCharCodeAt(path, i);
      else if (isSep(code)) break;
      else code = 47;

      if (isSep(code)) {
        if (lastSlash === i - 1 || dots === 1) {
          // noop
        } else if (dots === 2) {
          if (
            res.length < 2 ||
            lastSegmentLength !== 2 ||
            stringCharCodeAt(res, res.length - 1) !== 46 ||
            stringCharCodeAt(res, res.length - 2) !== 46
          ) {
            if (res.length > 2) {
              const lastSlashIdx = stringLastIndexOf(res, sep);
              if (lastSlashIdx === -1) {
                res = '';
                lastSegmentLength = 0;
              } else {
                res = stringSlice(res, 0, lastSlashIdx);
                lastSegmentLength = res.length - 1 - stringLastIndexOf(res, sep);
              }
              lastSlash = i;
              dots = 0;
              continue;
            } else if (res.length !== 0) {
              res = '';
              lastSegmentLength = 0;
              lastSlash = i;
              dots = 0;
              continue;
            }
          }
          if (allowAboveRoot) {
            res += res.length > 0 ? `${sep}..` : '..';
            lastSegmentLength = 2;
          }
        } else {
          if (res.length > 0) res += `${sep}${stringSlice(path, lastSlash + 1, i)}`;
          else res = stringSlice(path, lastSlash + 1, i);
          lastSegmentLength = i - lastSlash - 1;
        }
        lastSlash = i;
        dots = 0;
      } else if (code === 46 && dots !== -1) {
        ++dots;
      } else {
        dots = -1;
      }
    }
    return res;
  }

  function formatPath(sep, pathObject) {
    if (pathObject === null || typeof pathObject !== 'object') {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "pathObject" argument must be of type object.',
        TypeErrorCtor,
      );
    }
    const dir = pathObject.dir || pathObject.root;
    const base = pathObject.base || `${pathObject.name || ''}${pathObject.ext || ''}`;
    if (!dir) return base;
    return dir === pathObject.root ? `${dir}${base}` : `${dir}${sep}${base}`;
  }

  // ---- POSIX implementation ----
  const posix = {
    sep: '/',
    delimiter: ':',
    resolve(...args) {
      let resolvedPath = '';
      let resolvedAbsolute = false;
      for (let i = args.length - 1; i >= -1 && !resolvedAbsolute; i--) {
        const path = i >= 0 ? args[i] : '/';
        assertPath(path);
        if (path.length === 0) continue;
        resolvedPath = `${path}/${resolvedPath}`;
        resolvedAbsolute = stringCharCodeAt(path, 0) === 47;
      }
      resolvedPath = normalizeString(resolvedPath, !resolvedAbsolute, '/', isPosixSep);
      if (resolvedAbsolute) {
        return `/${resolvedPath}`;
      }
      return resolvedPath.length > 0 ? resolvedPath : '.';
    },
    normalize(path) {
      assertPath(path);
      if (path.length === 0) return '.';
      const isAbsolute = stringCharCodeAt(path, 0) === 47;
      const trailingSep = stringCharCodeAt(path, path.length - 1) === 47;
      let norm = normalizeString(path, !isAbsolute, '/', isPosixSep);
      if (norm.length === 0) {
        if (isAbsolute) return '/';
        return trailingSep ? './' : '.';
      }
      if (trailingSep) norm += '/';
      return isAbsolute ? `/${norm}` : norm;
    },
    isAbsolute(path) {
      assertPath(path);
      return path.length > 0 && stringCharCodeAt(path, 0) === 47;
    },
    join(...args) {
      if (args.length === 0) return '.';
      let joined;
      for (let i = 0; i < args.length; ++i) {
        const arg = args[i];
        assertPath(arg);
        if (arg.length > 0) {
          joined = joined === undefined ? arg : `${joined}/${arg}`;
        }
      }
      if (joined === undefined) return '.';
      return posix.normalize(joined);
    },
    relative(from, to) {
      assertPath(from);
      assertPath(to);
      if (from === to) return '';
      from = posix.resolve(from);
      to = posix.resolve(to);
      if (from === to) return '';
      const fromStart = 1;
      const fromEnd = from.length;
      const fromLen = fromEnd - fromStart;
      const toStart = 1;
      const toLen = to.length - toStart;
      const length = fromLen < toLen ? fromLen : toLen;
      let lastCommonSep = -1;
      let i = 0;
      for (; i < length; i++) {
        const fromCode = stringCharCodeAt(from, fromStart + i);
        if (fromCode !== stringCharCodeAt(to, toStart + i)) break;
        if (fromCode === 47) lastCommonSep = i;
      }
      if (i === length) {
        if (toLen > length) {
          if (stringCharCodeAt(to, toStart + i) === 47) return stringSlice(to, toStart + i + 1);
          if (i === 0) return stringSlice(to, toStart + i);
        } else if (fromLen > length) {
          if (stringCharCodeAt(from, fromStart + i) === 47) lastCommonSep = i;
          else if (i === 0) lastCommonSep = 0;
        }
      }
      let out = '';
      for (i = fromStart + lastCommonSep + 1; i <= fromEnd; ++i) {
        if (i === fromEnd || stringCharCodeAt(from, i) === 47) {
          out += out.length === 0 ? '..' : '/..';
        }
      }
      return `${out}${stringSlice(to, toStart + lastCommonSep)}`;
    },
    toNamespacedPath(path) {
      return path;
    },
    dirname(path) {
      assertPath(path);
      if (path.length === 0) return '.';
      const hasRoot = stringCharCodeAt(path, 0) === 47;
      let end = -1;
      let matchedSlash = true;
      for (let i = path.length - 1; i >= 1; --i) {
        if (stringCharCodeAt(path, i) === 47) {
          if (!matchedSlash) {
            end = i;
            break;
          }
        } else {
          matchedSlash = false;
        }
      }
      if (end === -1) return hasRoot ? '/' : '.';
      if (hasRoot && end === 1) return '//';
      return stringSlice(path, 0, end);
    },
    basename(path, suffix) {
      if (suffix !== undefined && typeof suffix !== 'string') {
        throw createNodeError(
          'ERR_INVALID_ARG_TYPE',
          'The "suffix" argument must be of type string.',
          TypeErrorCtor,
        );
      }
      assertPath(path);
      let start = 0;
      let end = -1;
      let matchedSlash = true;
      for (let i = path.length - 1; i >= 0; --i) {
        if (stringCharCodeAt(path, i) === 47) {
          if (!matchedSlash) {
            start = i + 1;
            break;
          }
        } else if (end === -1) {
          matchedSlash = false;
          end = i + 1;
        }
      }
      if (end === -1) return '';
      const base = stringSlice(path, start, end);
      if (
        suffix &&
        suffix.length > 0 &&
        suffix.length <= base.length &&
        stringEndsWith(base, suffix)
      ) {
        return stringSlice(base, 0, base.length - suffix.length);
      }
      return base;
    },
    extname(path) {
      assertPath(path);
      let startDot = -1;
      let startPart = 0;
      let end = -1;
      let matchedSlash = true;
      let preDotState = 0;
      for (let i = path.length - 1; i >= 0; --i) {
        const code = stringCharCodeAt(path, i);
        if (code === 47) {
          if (!matchedSlash) {
            startPart = i + 1;
            break;
          }
          continue;
        }
        if (end === -1) {
          matchedSlash = false;
          end = i + 1;
        }
        if (code === 46) {
          if (startDot === -1) startDot = i;
          else if (preDotState !== 1) preDotState = 1;
        } else if (startDot !== -1) {
          preDotState = -1;
        }
      }
      if (
        startDot === -1 ||
        end === -1 ||
        preDotState === 0 ||
        (preDotState === 1 && startDot === end - 1 && startDot === startPart + 1)
      ) {
        return '';
      }
      return stringSlice(path, startDot, end);
    },
    format(pathObject) {
      return formatPath('/', pathObject);
    },
    parse(path) {
      assertPath(path);
      const ret = { root: '', dir: '', base: '', ext: '', name: '' };
      if (path.length === 0) return ret;
      const isAbsolute = stringCharCodeAt(path, 0) === 47;
      if (isAbsolute) ret.root = '/';
      ret.base = posix.basename(path);
      ret.ext = posix.extname(ret.base);
      ret.name = stringSlice(ret.base, 0, ret.base.length - ret.ext.length);
      const dir = posix.dirname(path);
      ret.dir = dir === '.' && !stringStartsWith(path, './') && path !== '.' ? '' : dir;
      if (path === '/') {
        ret.dir = '/';
        ret.base = '';
        ret.name = '';
        ret.ext = '';
      }
      return ret;
    },
  };

  // ---- Pure-algorithmic Win32 implementation ----
  const win32 = {
    sep: '\\',
    delimiter: ';',
    isAbsolute(path) {
      assertPath(path);
      const len = path.length;
      if (len === 0) return false;
      const code = stringCharCodeAt(path, 0);
      return (
        isWinSep(code) ||
        (len > 2 &&
          isWindowsDeviceRoot(code) &&
          stringCharCodeAt(path, 1) === 58 &&
          isWinSep(stringCharCodeAt(path, 2)))
      );
    },
    normalize(path) {
      assertPath(path);
      const len = path.length;
      if (len === 0) return '.';
      let rootEnd = 0;
      let device;
      let isAbsolute = false;
      const code = stringCharCodeAt(path, 0);
      if (len === 1) return isWinSep(code) ? '\\' : path;
      if (isWinSep(code)) {
        isAbsolute = true;
        if (isWinSep(stringCharCodeAt(path, 1))) {
          let j = 2;
          let last = j;
          while (j < len && !isWinSep(stringCharCodeAt(path, j))) j++;
          if (j < len && j !== last) {
            const firstPart = stringSlice(path, last, j);
            last = j;
            while (j < len && isWinSep(stringCharCodeAt(path, j))) j++;
            if (j < len && j !== last) {
              last = j;
              while (j < len && !isWinSep(stringCharCodeAt(path, j))) j++;
              if (j === len) return `\\\\${firstPart}\\${stringSlice(path, last)}\\`;
              if (j !== last) {
                device = `\\\\${firstPart}\\${stringSlice(path, last, j)}`;
                rootEnd = j;
              }
            }
          }
        } else {
          rootEnd = 1;
        }
      } else if (isWindowsDeviceRoot(code) && stringCharCodeAt(path, 1) === 58) {
        device = stringSlice(path, 0, 2);
        rootEnd = 2;
        if (len > 2 && isWinSep(stringCharCodeAt(path, 2))) {
          isAbsolute = true;
          rootEnd = 3;
        }
      }
      let tail =
        rootEnd < len
          ? normalizeString(stringSlice(path, rootEnd), !isAbsolute, '\\', isWinSep)
          : '';
      if (tail.length === 0 && !isAbsolute) tail = '.';
      if (tail.length > 0 && isWinSep(stringCharCodeAt(path, len - 1))) tail += '\\';
      if (device === undefined) {
        return isAbsolute ? `\\${tail}` : tail;
      }
      return isAbsolute ? `${device}\\${tail}` : `${device}${tail}`;
    },
    join(...args) {
      if (args.length === 0) return '.';
      let joined;
      for (let i = 0; i < args.length; ++i) {
        const arg = args[i];
        assertPath(arg);
        if (arg.length > 0) {
          joined = joined === undefined ? arg : `${joined}\\${arg}`;
        }
      }
      if (joined === undefined) return '.';
      return win32.normalize(joined);
    },
    resolve(...args) {
      let resolvedDevice = '';
      let resolvedTail = '';
      let resolvedAbsolute = false;
      for (let i = args.length - 1; i >= -1; i--) {
        const path = i >= 0 ? args[i] : 'C:\\';
        assertPath(path);
        if (path.length === 0) continue;
        const len = path.length;
        let rootEnd = 0;
        let device = '';
        let isAbsolute = false;
        const code = stringCharCodeAt(path, 0);
        if (len === 1) {
          if (isWinSep(code)) {
            rootEnd = 1;
            isAbsolute = true;
          }
        } else if (isWinSep(code)) {
          isAbsolute = true;
          if (isWinSep(stringCharCodeAt(path, 1))) {
            let j = 2;
            let last = j;
            while (j < len && !isWinSep(stringCharCodeAt(path, j))) j++;
            if (j < len && j !== last) {
              const firstPart = stringSlice(path, last, j);
              last = j;
              while (j < len && isWinSep(stringCharCodeAt(path, j))) j++;
              if (j < len && j !== last) {
                last = j;
                while (j < len && !isWinSep(stringCharCodeAt(path, j))) j++;
                if (j === len) {
                  device = `\\\\${firstPart}\\${stringSlice(path, last)}`;
                  rootEnd = j;
                } else if (j !== last) {
                  device = `\\\\${firstPart}\\${stringSlice(path, last, j)}`;
                  rootEnd = j;
                }
              }
            }
          } else {
            rootEnd = 1;
          }
        } else if (isWindowsDeviceRoot(code) && stringCharCodeAt(path, 1) === 58) {
          device = stringSlice(path, 0, 2);
          rootEnd = 2;
          if (len > 2 && isWinSep(stringCharCodeAt(path, 2))) {
            isAbsolute = true;
            rootEnd = 3;
          }
        }
        if (device.length > 0) {
          if (resolvedDevice.length > 0) {
            if (stringToLowerCase(device) !== stringToLowerCase(resolvedDevice)) continue;
          } else {
            resolvedDevice = device;
          }
        }
        if (resolvedAbsolute) {
          if (resolvedDevice.length > 0) break;
        } else {
          resolvedTail = `${stringSlice(path, rootEnd)}\\${resolvedTail}`;
          resolvedAbsolute = isAbsolute;
          if (isAbsolute && resolvedDevice.length > 0) break;
        }
      }
      resolvedTail = normalizeString(resolvedTail, !resolvedAbsolute, '\\', isWinSep);
      return resolvedAbsolute
        ? `${resolvedDevice}\\${resolvedTail}`
        : `${resolvedDevice}${resolvedTail}` || '.';
    },
    relative(from, to) {
      assertPath(from);
      assertPath(to);
      if (from === to) return '';
      const fromOrig = win32.resolve(from);
      const toOrig = win32.resolve(to);
      if (fromOrig === toOrig) return '';
      const fromLow = stringToLowerCase(fromOrig);
      const toLow = stringToLowerCase(toOrig);
      if (fromLow === toLow) return '';
      const fromParts = stringSplit(fromOrig, '\\');
      const toParts = stringSplit(toOrig, '\\');
      if (stringToLowerCase(fromParts[0]) !== stringToLowerCase(toParts[0])) return toOrig;
      let i = 0;
      const minLen = fromParts.length < toParts.length ? fromParts.length : toParts.length;
      while (i < minLen && stringToLowerCase(fromParts[i]) === stringToLowerCase(toParts[i])) i++;
      const up = [];
      for (let j = i; j < fromParts.length; j++) {
        if (fromParts[j].length > 0) P.arrayPush(up, '..');
      }
      for (let j = i; j < toParts.length; j++) {
        if (toParts[j].length > 0) P.arrayPush(up, toParts[j]);
      }
      return arrayJoin(up, '\\');
    },
    toNamespacedPath(path) {
      return path;
    },
    dirname(path) {
      assertPath(path);
      const len = path.length;
      if (len === 0) return '.';
      let rootEnd = -1;
      let offset = 0;
      const code = stringCharCodeAt(path, 0);
      if (len === 1) return isWinSep(code) ? path : '.';
      if (isWinSep(code)) {
        rootEnd = offset = 1;
        if (isWinSep(stringCharCodeAt(path, 1))) {
          let j = 2;
          let last = j;
          while (j < len && !isWinSep(stringCharCodeAt(path, j))) j++;
          if (j < len && j !== last) {
            last = j;
            while (j < len && isWinSep(stringCharCodeAt(path, j))) j++;
            if (j < len && j !== last) {
              last = j;
              while (j < len && !isWinSep(stringCharCodeAt(path, j))) j++;
              if (j === len) return path;
              if (j !== last) {
                rootEnd = offset = j + 1;
              }
            }
          }
        }
      } else if (isWindowsDeviceRoot(code) && stringCharCodeAt(path, 1) === 58) {
        rootEnd = len > 2 && isWinSep(stringCharCodeAt(path, 2)) ? 3 : 2;
        offset = rootEnd;
      }
      let end = -1;
      let matchedSlash = true;
      for (let i = len - 1; i >= offset; --i) {
        if (isWinSep(stringCharCodeAt(path, i))) {
          if (!matchedSlash) {
            end = i;
            break;
          }
        } else {
          matchedSlash = false;
        }
      }
      if (end === -1) {
        if (rootEnd === -1) return '.';
        end = rootEnd;
      }
      return stringSlice(path, 0, end);
    },
    basename(path, suffix) {
      if (suffix !== undefined && typeof suffix !== 'string') {
        throw createNodeError(
          'ERR_INVALID_ARG_TYPE',
          'The "suffix" argument must be of type string.',
          TypeErrorCtor,
        );
      }
      assertPath(path);
      let start = 0;
      let end = -1;
      let matchedSlash = true;
      if (
        path.length >= 2 &&
        isWindowsDeviceRoot(stringCharCodeAt(path, 0)) &&
        stringCharCodeAt(path, 1) === 58
      ) {
        start = 2;
      } else if (
        path.length >= 2 &&
        isWinSep(stringCharCodeAt(path, 0)) &&
        isWinSep(stringCharCodeAt(path, 1))
      ) {
        let j = 2;
        let last = j;
        while (j < path.length && !isWinSep(stringCharCodeAt(path, j))) j++;
        if (j < path.length && j !== last) {
          last = j;
          while (j < path.length && isWinSep(stringCharCodeAt(path, j))) j++;
          if (j < path.length && j !== last) {
            last = j;
            while (j < path.length && !isWinSep(stringCharCodeAt(path, j))) j++;
            start = j;
          }
        }
      }
      for (let i = path.length - 1; i >= start; --i) {
        if (isWinSep(stringCharCodeAt(path, i))) {
          if (!matchedSlash) {
            start = i + 1;
            break;
          }
        } else if (end === -1) {
          matchedSlash = false;
          end = i + 1;
        }
      }
      if (end === -1) return '';
      const base = stringSlice(path, start, end);
      if (
        suffix &&
        suffix.length > 0 &&
        suffix.length <= base.length &&
        stringEndsWith(base, suffix)
      ) {
        return stringSlice(base, 0, base.length - suffix.length);
      }
      return base;
    },
    extname(path) {
      assertPath(path);
      let start = 0;
      let startDot = -1;
      let startPart = 0;
      let end = -1;
      let matchedSlash = true;
      let preDotState = 0;
      if (
        path.length >= 2 &&
        stringCharCodeAt(path, 1) === 58 &&
        isWindowsDeviceRoot(stringCharCodeAt(path, 0))
      ) {
        start = startPart = 2;
      }
      for (let i = path.length - 1; i >= start; --i) {
        const code = stringCharCodeAt(path, i);
        if (isWinSep(code)) {
          if (!matchedSlash) {
            startPart = i + 1;
            break;
          }
          continue;
        }
        if (end === -1) {
          matchedSlash = false;
          end = i + 1;
        }
        if (code === 46) {
          if (startDot === -1) startDot = i;
          else if (preDotState !== 1) preDotState = 1;
        } else if (startDot !== -1) {
          preDotState = -1;
        }
      }
      if (
        startDot === -1 ||
        end === -1 ||
        preDotState === 0 ||
        (preDotState === 1 && startDot === end - 1 && startDot === startPart + 1)
      ) {
        return '';
      }
      return stringSlice(path, startDot, end);
    },
    format(pathObject) {
      return formatPath('\\', pathObject);
    },
    parse(path) {
      assertPath(path);
      const ret = { root: '', dir: '', base: '', ext: '', name: '' };
      if (path.length === 0) return ret;
      if (
        path.length >= 2 &&
        isWindowsDeviceRoot(stringCharCodeAt(path, 0)) &&
        stringCharCodeAt(path, 1) === 58
      ) {
        ret.root =
          path.length > 2 && isWinSep(stringCharCodeAt(path, 2))
            ? stringSlice(path, 0, 3)
            : stringSlice(path, 0, 2);
      } else if (isWinSep(stringCharCodeAt(path, 0))) {
        ret.root = stringSlice(path, 0, 1);
      }
      ret.base = win32.basename(path);
      ret.ext = win32.extname(ret.base);
      ret.name = stringSlice(ret.base, 0, ret.base.length - ret.ext.length);
      const dir = win32.dirname(path);
      ret.dir =
        dir === '.' &&
        !stringStartsWith(path, '.\\') &&
        !stringStartsWith(path, './') &&
        path !== '.'
          ? ''
          : dir;
      return ret;
    },
  };

  posix.posix = posix;
  posix.win32 = win32;
  win32.posix = posix;
  win32.win32 = win32;

  const posixModule = { ...posix, default: posix };
  const win32Module = { ...win32, default: win32 };
  return { pathModule: posixModule, posixModule, win32Module };
}
