// Lazy .rodata bytecode entrypoint for core Node.js modules (deserialized ONLY
// on first import / getBuiltinModule of any core module).

import { createPathModules } from './path.js';
import { createEventsModule } from './events.js';
import { createUtilModules } from './util.js';
import { createUrlAndQsModules } from './url_qs.js';
import { createAssertAndDecoderModules } from './assert_decoder.js';
import { createObservableModules } from './observables.js';
import { createMiscModules } from './misc_modules.js';

export function initNodeCoreModules(P, native, globalsState) {
  const { pathModule, posixModule, win32Module } = createPathModules(P);
  const eventsModule = createEventsModule(P);
  const { utilModule, utilTypesModule } = createUtilModules(
    P,
    native,
    globalsState.bufferModule,
    globalsState.processModule.default,
  );
  const { urlModule, querystringModule } = createUrlAndQsModules(P);
  const { assertModule, assertStrictModule, stringDecoderModule } = createAssertAndDecoderModules(
    P,
    utilModule,
    globalsState.bufferModule,
  );
  const {
    asyncHooksModule,
    diagnosticsChannelModule,
    timersModule,
    timersPromisesModule,
    perfHooksModule,
  } = createObservableModules(P, native, globalsState);
  const { moduleModule, netModule, osModule, ttyModule, consoleModule, constantsModule } =
    createMiscModules(P, native, globalsState);

  return {
    __proto__: null,
    'node:path': pathModule,
    'node:path/posix': posixModule,
    'node:path/win32': win32Module,
    'node:events': eventsModule,
    'node:util': utilModule,
    'node:util/types': utilTypesModule,
    'node:url': urlModule,
    'node:querystring': querystringModule,
    'node:assert': assertModule,
    'node:assert/strict': assertStrictModule,
    'node:string_decoder': stringDecoderModule,
    'node:async_hooks': asyncHooksModule,
    'node:diagnostics_channel': diagnosticsChannelModule,
    'node:timers': timersModule,
    'node:timers/promises': timersPromisesModule,
    'node:perf_hooks': perfHooksModule,
    'node:module': moduleModule,
    'node:net': netModule,
    'node:os': osModule,
    'node:tty': ttyModule,
    'node:console': consoleModule,
    'node:constants': constantsModule,
  };
}
