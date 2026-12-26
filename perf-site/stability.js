// Generated from docs/data/stability-v070.json (clean Release+LTO stability measurements).
window.WORKERLET_PERF_STABILITY = {
  "commit": "2a1a5f8f4d64a0780a78b993ec8a6d4befb52f73",
  "machine": "Intel i5-12400F, WSL2 Linux, Release with LTO",
  "measuredDateUTC": "2026-12-23",
  "nodeDriver": "24.14.0",
  "schema": 1,
  "sse30m": {
    "activeStreamingSec": 1802.094,
    "appSchema": "capsid/app-v3",
    "digestSha256": "61d97001725bf419b4cdc6c3b5cc56c0797f04a213a4d40c8361b16ee05bed8c",
    "hostPssDeltaOpen1mTo30mKiB": -1668,
    "hostPssOpen1mKiB": 8819,
    "hostPssOpen30mKiB": 7151,
    "hostPssSettledKiB": 7263,
    "hostPssWarmIdleKiB": 8812,
    "hostSha256": "b28283e61ebd4d59b499535d2e2a01c0edc80f6cadb11455776148fbd9421b0a",
    "instrumentedHarnessSHA256": "5baedd1ea504f74aed0de3183264bf700adf6a241990eddc5b54fef16f97bd30",
    "intervalMs": 100,
    "ok": true,
    "preEofHoldSeconds": 5,
    "requestTimeoutSeconds": 2700,
    "sameWorkerPid": true,
    "samplingIntervalEvents": 600,
    "timeline": [
      {
        "elapsedSec": 0.004,
        "hostPssKiB": 8812,
        "label": "warm-idle-before",
        "received": 0,
        "workerPssKiB": 7697
      },
      {
        "elapsedSec": 60.079,
        "hostPssKiB": 8819,
        "label": "open-1m",
        "received": 600,
        "workerPssKiB": 7908
      },
      {
        "elapsedSec": 120.125,
        "hostPssKiB": 8819,
        "label": "open-2m",
        "received": 1200,
        "workerPssKiB": 7908
      },
      {
        "elapsedSec": 180.198,
        "hostPssKiB": 7151,
        "label": "open-3m",
        "received": 1800,
        "workerPssKiB": 7340
      },
      {
        "elapsedSec": 240.254,
        "hostPssKiB": 7151,
        "label": "open-4m",
        "received": 2400,
        "workerPssKiB": 7340
      },
      {
        "elapsedSec": 300.322,
        "hostPssKiB": 7151,
        "label": "open-5m",
        "received": 3000,
        "workerPssKiB": 7340
      },
      {
        "elapsedSec": 360.403,
        "hostPssKiB": 7151,
        "label": "open-6m",
        "received": 3600,
        "workerPssKiB": 7340
      },
      {
        "elapsedSec": 420.48,
        "hostPssKiB": 7151,
        "label": "open-7m",
        "received": 4200,
        "workerPssKiB": 7340
      },
      {
        "elapsedSec": 480.543,
        "hostPssKiB": 7151,
        "label": "open-8m",
        "received": 4800,
        "workerPssKiB": 7340
      },
      {
        "elapsedSec": 540.601,
        "hostPssKiB": 7151,
        "label": "open-9m",
        "received": 5400,
        "workerPssKiB": 7340
      },
      {
        "elapsedSec": 600.676,
        "hostPssKiB": 7151,
        "label": "open-10m",
        "received": 6000,
        "workerPssKiB": 7340
      },
      {
        "elapsedSec": 660.745,
        "hostPssKiB": 7150,
        "label": "open-11m",
        "received": 6600,
        "workerPssKiB": 7338
      },
      {
        "elapsedSec": 720.805,
        "hostPssKiB": 7150,
        "label": "open-12m",
        "received": 7200,
        "workerPssKiB": 7338
      },
      {
        "elapsedSec": 780.874,
        "hostPssKiB": 7150,
        "label": "open-13m",
        "received": 7800,
        "workerPssKiB": 7338
      },
      {
        "elapsedSec": 840.941,
        "hostPssKiB": 7150,
        "label": "open-14m",
        "received": 8400,
        "workerPssKiB": 7338
      },
      {
        "elapsedSec": 901.012,
        "hostPssKiB": 7150,
        "label": "open-15m",
        "received": 9000,
        "workerPssKiB": 7338
      },
      {
        "elapsedSec": 961.074,
        "hostPssKiB": 7150,
        "label": "open-16m",
        "received": 9600,
        "workerPssKiB": 7338
      },
      {
        "elapsedSec": 1021.148,
        "hostPssKiB": 7150,
        "label": "open-17m",
        "received": 10200,
        "workerPssKiB": 7338
      },
      {
        "elapsedSec": 1081.226,
        "hostPssKiB": 7150,
        "label": "open-18m",
        "received": 10800,
        "workerPssKiB": 7338
      },
      {
        "elapsedSec": 1141.303,
        "hostPssKiB": 7150,
        "label": "open-19m",
        "received": 11400,
        "workerPssKiB": 7338
      },
      {
        "elapsedSec": 1201.387,
        "hostPssKiB": 7150,
        "label": "open-20m",
        "received": 12000,
        "workerPssKiB": 7338
      },
      {
        "elapsedSec": 1261.462,
        "hostPssKiB": 7147,
        "label": "open-21m",
        "received": 12600,
        "workerPssKiB": 7336
      },
      {
        "elapsedSec": 1321.524,
        "hostPssKiB": 7146,
        "label": "open-22m",
        "received": 13200,
        "workerPssKiB": 7329
      },
      {
        "elapsedSec": 1381.598,
        "hostPssKiB": 7151,
        "label": "open-23m",
        "received": 13800,
        "workerPssKiB": 7340
      },
      {
        "elapsedSec": 1441.689,
        "hostPssKiB": 7151,
        "label": "open-24m",
        "received": 14400,
        "workerPssKiB": 7340
      },
      {
        "elapsedSec": 1501.758,
        "hostPssKiB": 7151,
        "label": "open-25m",
        "received": 15000,
        "workerPssKiB": 7340
      },
      {
        "elapsedSec": 1561.82,
        "hostPssKiB": 7151,
        "label": "open-26m",
        "received": 15600,
        "workerPssKiB": 7340
      },
      {
        "elapsedSec": 1621.882,
        "hostPssKiB": 7151,
        "label": "open-27m",
        "received": 16200,
        "workerPssKiB": 7340
      },
      {
        "elapsedSec": 1681.953,
        "hostPssKiB": 7151,
        "label": "open-28m",
        "received": 16800,
        "workerPssKiB": 7340
      },
      {
        "elapsedSec": 1742.018,
        "hostPssKiB": 7151,
        "label": "open-29m",
        "received": 17400,
        "workerPssKiB": 7340
      },
      {
        "elapsedSec": 1802.094,
        "hostPssKiB": 7151,
        "label": "open-30m-pre-eof",
        "received": 18000,
        "workerPssKiB": 7340
      },
      {
        "elapsedSec": 1808.098,
        "hostPssKiB": 7263,
        "label": "settled-post-eof",
        "received": 18000,
        "workerPssKiB": 7628
      }
    ],
    "totalEvents": 18000,
    "totalOpenSec": 1807.091,
    "workerPid": 895594,
    "workerPssDeltaOpen1mTo30mKiB": -568,
    "workerPssOpen1mKiB": 7908,
    "workerPssOpen30mKiB": 7340,
    "workerPssSettledKiB": 7628,
    "workerPssWarmIdleKiB": 7697,
    "workerSha256": "9a08a828009b7908bd003113a67e8be1bb2e8a2e0569d9dbca38d5ea639a02ed"
  },
  "sseGated": {
    "local": {
      "ok": true,
      "received": 80000,
      "sameWorkerPid": true,
      "totalChunks": 80000
    },
    "managed": {
      "ok": true,
      "received": 80000,
      "sameWorkerPid": true,
      "totalChunks": 80000
    }
  },
  "streams80k": {
    "chunksPerRun": 80000,
    "lifecycleControls": {
      "abortPipeTo": true,
      "backpressure": true,
      "cancel": true
    },
    "maxOpenExcursionBytes": 0,
    "pipelines": [
      {
        "allPassed": true,
        "chunks": 80000,
        "heapSeries": [
          {
            "deliveredChunks": 0,
            "label": "idle_baseline",
            "memoryUsedSize": 875587
          },
          {
            "deliveredChunks": 0,
            "label": "cp_0_open",
            "memoryUsedSize": 891139
          },
          {
            "deliveredChunks": 20000,
            "label": "cp_20000_open",
            "memoryUsedSize": 893583
          },
          {
            "deliveredChunks": 40000,
            "label": "cp_40000_open",
            "memoryUsedSize": 893583
          },
          {
            "deliveredChunks": 60000,
            "label": "cp_60000_open",
            "memoryUsedSize": 893583
          },
          {
            "deliveredChunks": 80000,
            "label": "cp_80000_open",
            "memoryUsedSize": 893583
          },
          {
            "deliveredChunks": 0,
            "label": "cp_80000_settled",
            "memoryUsedSize": 884703
          }
        ],
        "maxOpenExcursionBytes": 0,
        "maxSettledDeltaBytes": 9116,
        "minSettledDeltaBytes": 9116,
        "mode": "direct",
        "runs": 5,
        "slopeBytesPerChunk": 0.0
      },
      {
        "allPassed": true,
        "chunks": 80000,
        "heapSeries": [
          {
            "deliveredChunks": 0,
            "label": "idle_baseline",
            "memoryUsedSize": 923427
          },
          {
            "deliveredChunks": 0,
            "label": "cp_0_open",
            "memoryUsedSize": 967939
          },
          {
            "deliveredChunks": 20000,
            "label": "cp_20000_open",
            "memoryUsedSize": 972936
          },
          {
            "deliveredChunks": 40000,
            "label": "cp_40000_open",
            "memoryUsedSize": 972936
          },
          {
            "deliveredChunks": 60000,
            "label": "cp_60000_open",
            "memoryUsedSize": 972936
          },
          {
            "deliveredChunks": 80000,
            "label": "cp_80000_open",
            "memoryUsedSize": 972936
          },
          {
            "deliveredChunks": 0,
            "label": "cp_80000_settled",
            "memoryUsedSize": 948408
          }
        ],
        "maxOpenExcursionBytes": 0,
        "maxSettledDeltaBytes": 24981,
        "minSettledDeltaBytes": 24981,
        "mode": "pipeThrough-1",
        "runs": 5,
        "slopeBytesPerChunk": 0.0
      },
      {
        "allPassed": true,
        "chunks": 80000,
        "heapSeries": [
          {
            "deliveredChunks": 0,
            "label": "idle_baseline",
            "memoryUsedSize": 951963
          },
          {
            "deliveredChunks": 0,
            "label": "cp_0_open",
            "memoryUsedSize": 1037731
          },
          {
            "deliveredChunks": 20000,
            "label": "cp_20000_open",
            "memoryUsedSize": 1041912
          },
          {
            "deliveredChunks": 40000,
            "label": "cp_40000_open",
            "memoryUsedSize": 1041912
          },
          {
            "deliveredChunks": 60000,
            "label": "cp_60000_open",
            "memoryUsedSize": 1041912
          },
          {
            "deliveredChunks": 80000,
            "label": "cp_80000_open",
            "memoryUsedSize": 1041912
          },
          {
            "deliveredChunks": 0,
            "label": "cp_80000_settled",
            "memoryUsedSize": 967648
          }
        ],
        "maxOpenExcursionBytes": 0,
        "maxSettledDeltaBytes": 15685,
        "minSettledDeltaBytes": 15685,
        "mode": "pipeThrough-4",
        "runs": 5,
        "slopeBytesPerChunk": 0.0
      },
      {
        "allPassed": true,
        "chunks": 80000,
        "heapSeries": [
          {
            "deliveredChunks": 0,
            "label": "idle_baseline",
            "memoryUsedSize": 918447
          },
          {
            "deliveredChunks": 0,
            "label": "cp_0_open",
            "memoryUsedSize": 961947
          },
          {
            "deliveredChunks": 20000,
            "label": "cp_20000_open",
            "memoryUsedSize": 965730
          },
          {
            "deliveredChunks": 40000,
            "label": "cp_40000_open",
            "memoryUsedSize": 965730
          },
          {
            "deliveredChunks": 60000,
            "label": "cp_60000_open",
            "memoryUsedSize": 965730
          },
          {
            "deliveredChunks": 80000,
            "label": "cp_80000_open",
            "memoryUsedSize": 965730
          },
          {
            "deliveredChunks": 0,
            "label": "cp_80000_settled",
            "memoryUsedSize": 941882
          }
        ],
        "maxOpenExcursionBytes": 0,
        "maxSettledDeltaBytes": 23435,
        "minSettledDeltaBytes": 23435,
        "mode": "pipeTo",
        "runs": 5,
        "slopeBytesPerChunk": 0.0
      },
      {
        "allPassed": true,
        "chunks": 80000,
        "heapSeries": [
          {
            "deliveredChunks": 0,
            "label": "idle_baseline",
            "memoryUsedSize": 890669
          },
          {
            "deliveredChunks": 0,
            "label": "cp_0_open",
            "memoryUsedSize": 926221
          },
          {
            "deliveredChunks": 20000,
            "label": "cp_20000_open",
            "memoryUsedSize": 926325
          },
          {
            "deliveredChunks": 40000,
            "label": "cp_40000_open",
            "memoryUsedSize": 926325
          },
          {
            "deliveredChunks": 60000,
            "label": "cp_60000_open",
            "memoryUsedSize": 926325
          },
          {
            "deliveredChunks": 80000,
            "label": "cp_80000_open",
            "memoryUsedSize": 926325
          },
          {
            "deliveredChunks": 0,
            "label": "cp_80000_settled",
            "memoryUsedSize": 895989
          }
        ],
        "maxOpenExcursionBytes": 0,
        "maxSettledDeltaBytes": 5320,
        "minSettledDeltaBytes": 5320,
        "mode": "manual-4",
        "runs": 5,
        "slopeBytesPerChunk": 0.0
      }
    ],
    "repeatsPerPipeline": 5,
    "retainControlDetectedBytes": 32460000,
    "retainControlSeries": [
      {
        "deliveredChunks": 0,
        "label": "idle_baseline",
        "memoryUsedSize": 875587
      },
      {
        "deliveredChunks": 0,
        "label": "cp_0_open",
        "memoryUsedSize": 891227
      },
      {
        "deliveredChunks": 20000,
        "label": "cp_20000_open",
        "memoryUsedSize": 11702833
      },
      {
        "deliveredChunks": 40000,
        "label": "cp_40000_open",
        "memoryUsedSize": 22522833
      },
      {
        "deliveredChunks": 60000,
        "label": "cp_60000_open",
        "memoryUsedSize": 33342833
      },
      {
        "deliveredChunks": 80000,
        "label": "cp_80000_open",
        "memoryUsedSize": 44162833
      },
      {
        "deliveredChunks": 0,
        "label": "cp_80000_settled",
        "memoryUsedSize": 884975
      }
    ],
    "totalRuns": 25,
    "workerSha256": "9a08a828009b7908bd003113a67e8be1bb2e8a2e0569d9dbca38d5ea639a02ed"
  },
  "version": "0.7.0",
  "websocket": {
    "backpressure": {
      "frameSizeBytes": 4096,
      "pausedAtReceived": 32,
      "producerStalled": true,
      "received": 4000,
      "stalledProduced": 1775,
      "totalFrames": 4000
    },
    "churn": {
      "abortiveRst": 50,
      "cleanClose": 150,
      "elapsedSec": 0.33,
      "hostFdDelta": 0,
      "hostPssDeltaKiB": 0,
      "totalLifecycles": 200,
      "workerFdDelta": 0
    },
    "concurrent": {
      "clients": 32,
      "elapsedSec": 0.79,
      "framesPerClient": 500,
      "hostFdsAfter": 17,
      "hostFdsBefore": 17,
      "hostFdsOpenAll": 49,
      "totalFrames": 16000,
      "workerPssOpenAllKiB": 8574
    },
    "echoRepeats": {
      "0.6.1": {
        "framesPerSec": [
          40201,
          37914.7,
          38461.5,
          40201,
          38095.2
        ],
        "medianFramesPerSec": 38461.5
      },
      "0.7.0": {
        "framesPerSec": [
          37735.8,
          38647.3,
          25316.5,
          38835,
          38647.3
        ],
        "medianFramesPerSec": 38647.3
      }
    },
    "hostSha256": "b28283e61ebd4d59b499535d2e2a01c0edc80f6cadb11455776148fbd9421b0a",
    "longEcho": {
      "binaryFrames": 40000,
      "digestSha256": "64a1137b9f72ee654904b0a74afbd199586fb9bdaf05383392eb9ab383aafb92",
      "elapsedSec": 4.12,
      "framesPerSec": 19417.5,
      "hostPssDelta40kTo80kKiB": 0,
      "samples": [
        {
          "hostFds": 17,
          "hostPssKiB": 8320,
          "label": "warm-idle-before",
          "workerFds": 10,
          "workerPssKiB": 7514
        },
        {
          "hostFds": 18,
          "hostPssKiB": 8508,
          "label": "open-20000",
          "workerFds": 10,
          "workerPssKiB": 7730
        },
        {
          "hostFds": 18,
          "hostPssKiB": 8528,
          "label": "open-40000",
          "workerFds": 10,
          "workerPssKiB": 7738
        },
        {
          "hostFds": 18,
          "hostPssKiB": 8528,
          "label": "open-60000",
          "workerFds": 10,
          "workerPssKiB": 7738
        },
        {
          "hostFds": 18,
          "hostPssKiB": 8528,
          "label": "open-80000-pre-close",
          "workerFds": 10,
          "workerPssKiB": 7738
        },
        {
          "hostFds": 17,
          "hostPssKiB": 8528,
          "label": "settled-post-close",
          "workerFds": 10,
          "workerPssKiB": 7738
        }
      ],
      "textFrames": 40000,
      "totalFrames": 80000,
      "workerPssDelta20kTo80kKiB": 8,
      "workerPssDelta40kTo80kKiB": 0,
      "workerPssOpen20kKiB": 7730,
      "workerPssOpen80kKiB": 7738
    },
    "ok": true,
    "workerPid": 895477,
    "workerSha256": "9a08a828009b7908bd003113a67e8be1bb2e8a2e0569d9dbca38d5ea639a02ed"
  }
};
