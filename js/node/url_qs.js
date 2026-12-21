// Capsid node:url and node:querystring implementations (PROTO-ISO-01).

export function createUrlAndQsModules(P) {
  const {
    URL: URLCtor,
    URLSearchParams: URLSearchParamsCtor,
    TypeError: TypeErrorCtor,
    objectCreate,
    objectKeys,
    arrayIsArray,
    arrayPush,
    arrayJoin,
    stringSlice,
    stringSplit,
    stringIndexOf,
    stringStartsWith,
    stringReplace,
    createNodeError,
  } = P;

  // ---- node:querystring ----
  function qsEscape(str) {
    return encodeURIComponent(P.String(str));
  }

  function qsUnescape(str) {
    const s = stringReplace(P.String(str), /\+/g, ' ');
    try {
      return decodeURIComponent(s);
    } catch {
      return s;
    }
  }

  function qsParse(str, sep = '&', eq = '=', options) {
    const out = objectCreate(null);
    if (typeof str !== 'string' || str.length === 0) return out;
    const decodeFn =
      options && typeof options.decodeURIComponent === 'function'
        ? options.decodeURIComponent
        : qsUnescape;
    const maxKeys = options && typeof options.maxKeys === 'number' ? options.maxKeys : 1000;
    const pairs = stringSplit(str, sep || '&');
    const limit = maxKeys > 0 && pairs.length > maxKeys ? maxKeys : pairs.length;
    const eqStr = eq || '=';
    for (let i = 0; i < limit; i++) {
      const part = pairs[i];
      if (part.length === 0) continue;
      const idx = stringIndexOf(part, eqStr);
      const rawK = idx >= 0 ? stringSlice(part, 0, idx) : part;
      const rawV = idx >= 0 ? stringSlice(part, idx + eqStr.length) : '';
      const k = decodeFn(rawK);
      const v = decodeFn(rawV);
      if (out[k] === undefined) {
        out[k] = v;
      } else if (arrayIsArray(out[k])) {
        arrayPush(out[k], v);
      } else {
        out[k] = [out[k], v];
      }
    }
    return out;
  }

  function qsStringify(obj, sep = '&', eq = '=', options) {
    if (obj === null || typeof obj !== 'object') return '';
    const encodeFn =
      options && typeof options.encodeURIComponent === 'function'
        ? options.encodeURIComponent
        : qsEscape;
    const keys = objectKeys(obj);
    const parts = [];
    for (let i = 0; i < keys.length; i++) {
      const k = keys[i];
      const v = obj[k];
      const ek = encodeFn(k);
      if (arrayIsArray(v)) {
        for (let j = 0; j < v.length; j++) {
          const item = v[j];
          const sv =
            typeof item === 'string' || typeof item === 'number' || typeof item === 'boolean'
              ? encodeFn(P.String(item))
              : '';
          arrayPush(parts, `${ek}${eq}${sv}`);
        }
      } else {
        const sv =
          typeof v === 'string' || typeof v === 'number' || typeof v === 'boolean'
            ? encodeFn(P.String(v))
            : '';
        arrayPush(parts, `${ek}${eq}${sv}`);
      }
    }
    return arrayJoin(parts, sep);
  }

  const querystringModule = {
    parse: qsParse,
    decode: qsParse,
    stringify: qsStringify,
    encode: qsStringify,
    escape: qsEscape,
    unescape: qsUnescape,
  };
  querystringModule.default = querystringModule;

  // ---- node:url ----
  function fileURLToPath(url) {
    const u = typeof url === 'string' ? new URLCtor(url) : url;
    if (!(u instanceof URLCtor) || u.protocol !== 'file:') {
      throw createNodeError(
        'ERR_INVALID_URL_SCHEME',
        'The URL must be of scheme file',
        TypeErrorCtor,
      );
    }
    if (u.hostname !== '' && u.hostname !== 'localhost') {
      throw createNodeError(
        'ERR_INVALID_FILE_URL_HOST',
        'File URL host must be "localhost" or empty',
        TypeErrorCtor,
      );
    }
    const decoded = decodeURIComponent(u.pathname);
    if (stringIndexOf(decoded, '\0') !== -1) {
      throw createNodeError(
        'ERR_INVALID_FILE_URL_PATH',
        'File URL path must not contain NUL bytes',
        TypeErrorCtor,
      );
    }
    return decoded;
  }

  function pathToFileURL(filepath) {
    if (typeof filepath !== 'string') {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "path" argument must be of type string.',
        TypeErrorCtor,
      );
    }
    const resolved = stringStartsWith(filepath, '/') ? filepath : `/${filepath}`;
    const u = new URLCtor('file:///');
    u.pathname = resolved;
    return u;
  }

  function domainToASCII(domain) {
    try {
      return new URLCtor(`http://${domain}`).hostname;
    } catch {
      return '';
    }
  }

  function domainToUnicode(domain) {
    return domainToASCII(domain);
  }

  function urlFormat(urlObject, options) {
    if (typeof urlObject === 'string') return new URLCtor(urlObject).href;
    if (urlObject instanceof URLCtor) {
      if (!options) return urlObject.href;
      let href = urlObject.href;
      if (options.fragment === false) {
        const hashIdx = stringIndexOf(href, '#');
        if (hashIdx !== -1) href = stringSlice(href, 0, hashIdx);
      }
      if (options.search === false) {
        const qIdx = stringIndexOf(href, '?');
        if (qIdx !== -1) {
          const hashIdx = stringIndexOf(href, '#', qIdx);
          href =
            hashIdx !== -1
              ? stringSlice(href, 0, qIdx) + stringSlice(href, hashIdx)
              : stringSlice(href, 0, qIdx);
        }
      }
      if (options.auth === false && (urlObject.username || urlObject.password)) {
        const clone = new URLCtor(href);
        clone.username = '';
        clone.password = '';
        href = clone.href;
      }
      return href;
    }
    if (urlObject && typeof urlObject === 'object') {
      const protocol = urlObject.protocol
        ? P.stringEndsWith(urlObject.protocol, ':')
          ? urlObject.protocol
          : `${urlObject.protocol}:`
        : '';
      const slashes =
        urlObject.slashes ||
        protocol === 'http:' ||
        protocol === 'https:' ||
        protocol === 'ws:' ||
        protocol === 'wss:' ||
        protocol === 'file:'
          ? '//'
          : '';
      const auth = urlObject.auth ? `${urlObject.auth}@` : '';
      const host =
        urlObject.host ||
        (urlObject.hostname
          ? urlObject.port
            ? `${urlObject.hostname}:${urlObject.port}`
            : urlObject.hostname
          : '');
      const pathname = urlObject.pathname || '';
      const search =
        urlObject.search ||
        (urlObject.query
          ? `?${typeof urlObject.query === 'string' ? urlObject.query : qsStringify(urlObject.query)}`
          : '');
      const hash = urlObject.hash
        ? stringStartsWith(urlObject.hash, '#')
          ? urlObject.hash
          : `#${urlObject.hash}`
        : '';
      return `${protocol}${slashes}${auth}${host}${pathname}${search}${hash}`;
    }
    throw createNodeError(
      'ERR_INVALID_ARG_TYPE',
      'The "urlObject" argument must be an object or string.',
      TypeErrorCtor,
    );
  }

  function urlParse(urlStr, parseQueryString = false) {
    if (typeof urlStr !== 'string') {
      throw createNodeError(
        'ERR_INVALID_ARG_TYPE',
        'The "url" argument must be of type string.',
        TypeErrorCtor,
      );
    }
    try {
      const hasScheme = /^[a-zA-Z][a-zA-Z0-9+.-]*:/.test(urlStr);
      const u = hasScheme ? new URLCtor(urlStr) : new URLCtor(urlStr, 'http://capsid.invalid');
      const queryRaw = u.search ? stringSlice(u.search, 1) : null;
      return {
        protocol: hasScheme ? u.protocol : null,
        slashes: hasScheme ? stringStartsWith(stringSlice(urlStr, u.protocol.length), '//') : null,
        auth:
          hasScheme && (u.username || u.password)
            ? u.password
              ? `${u.username}:${u.password}`
              : u.username
            : null,
        host: hasScheme ? u.host : null,
        port: hasScheme && u.port ? u.port : null,
        hostname: hasScheme ? u.hostname : null,
        hash: u.hash || null,
        search: u.search || null,
        query: parseQueryString ? qsParse(queryRaw || '') : queryRaw,
        pathname: u.pathname,
        path: u.pathname + (u.search || ''),
        href: hasScheme ? u.href : urlStr,
      };
    } catch {
      return {
        protocol: null,
        slashes: null,
        auth: null,
        host: null,
        port: null,
        hostname: null,
        hash: null,
        search: null,
        query: parseQueryString ? objectCreate(null) : null,
        pathname: urlStr,
        path: urlStr,
        href: urlStr,
      };
    }
  }

  function urlResolve(from, to) {
    return new URLCtor(to, from).href;
  }

  function urlToHttpOptions(u) {
    return {
      protocol: u.protocol,
      hostname: u.hostname,
      hash: u.hash,
      search: u.search,
      pathname: u.pathname,
      path: `${u.pathname || ''}${u.search || ''}`,
      href: u.href,
      port: u.port !== '' ? P.Number(u.port) : undefined,
      auth:
        u.username || u.password
          ? `${decodeURIComponent(u.username)}:${decodeURIComponent(u.password)}`
          : undefined,
    };
  }

  const urlModule = {
    URL: URLCtor,
    URLSearchParams: URLSearchParamsCtor,
    fileURLToPath,
    pathToFileURL,
    domainToASCII,
    domainToUnicode,
    format: urlFormat,
    parse: urlParse,
    resolve: urlResolve,
    urlToHttpOptions,
  };
  urlModule.default = urlModule;

  return { urlModule, querystringModule };
}
