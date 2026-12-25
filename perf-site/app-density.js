// Generated from docs/data/app-density-v070.json. Fixed-count observation only.
window.WORKERLET_APP_DENSITY = {
  "budgetMiB": 2048,
  "commit": "2a1a5f8f4d64a0780a78b993ec8a6d4befb52f73",
  "date": "2026-12-24",
  "fits": {
    "capsid": {
      "activeMiB": {
        "estimatedApps": 732.233876,
        "fixedMiB": 16.871094,
        "lastTwoPointsApps": 732.708495,
        "maxResidualMiB": 0.229004,
        "perAppMiB": 2.77388
      },
      "firstMiB": {
        "estimatedApps": 797.821569,
        "fixedMiB": 16.636811,
        "lastTwoPointsApps": 798.426012,
        "maxResidualMiB": 0.23741,
        "perAppMiB": 2.546137
      },
      "highestSampleMiB": {
        "estimatedApps": 719.892869,
        "fixedMiB": 16.898121,
        "lastTwoPointsApps": 720.386181,
        "maxResidualMiB": 0.248034,
        "perAppMiB": 2.821395
      },
      "warmMiB": {
        "estimatedApps": 743.525988,
        "fixedMiB": 16.895976,
        "lastTwoPointsApps": 744.036712,
        "maxResidualMiB": 0.237456,
        "perAppMiB": 2.731719
      }
    },
    "workerd": {
      "activeMiB": {
        "estimatedApps": 362.727015,
        "fixedMiB": 71.477394,
        "lastTwoPointsApps": 362.30371,
        "maxResidualMiB": 1.428249,
        "perAppMiB": 5.449064
      },
      "firstMiB": {
        "estimatedApps": 669.295033,
        "fixedMiB": 69.462693,
        "lastTwoPointsApps": 669.99984,
        "maxResidualMiB": 0.41265,
        "perAppMiB": 2.956151
      },
      "highestSampleMiB": {
        "estimatedApps": 335.228519,
        "fixedMiB": 84.093691,
        "lastTwoPointsApps": 337.588381,
        "maxResidualMiB": 10.323697,
        "perAppMiB": 5.858411
      },
      "warmMiB": {
        "estimatedApps": 395.172988,
        "fixedMiB": 76.29803,
        "lastTwoPointsApps": 395.250058,
        "maxResidualMiB": 0.193947,
        "perAppMiB": 4.989465
      }
    }
  },
  "observed": [
    {
      "activeMiB": 105.504395,
      "apps": 32,
      "firstMiB": 97.977539,
      "highestSampleMiB": 107.041016,
      "p95Ms": 1.337538,
      "p99Ms": 1.632023,
      "rounds": 4,
      "stack": "capsid",
      "warmMiB": 104.175293,
      "worstAppP95Ms": 1.558549
    },
    {
      "activeMiB": 372.156738,
      "apps": 128,
      "firstMiB": 342.779785,
      "highestSampleMiB": 378.284668,
      "p95Ms": 1.248865,
      "p99Ms": 1.556393,
      "rounds": 2,
      "stack": "capsid",
      "warmMiB": 366.793457,
      "worstAppP95Ms": 1.519188
    },
    {
      "activeMiB": 726.88623,
      "apps": 256,
      "firstMiB": 668.346191,
      "highestSampleMiB": 739.068848,
      "p95Ms": 1.095629,
      "p99Ms": 1.370209,
      "rounds": 2,
      "stack": "capsid",
      "warmMiB": 716.114258,
      "worstAppP95Ms": 1.579733
    },
    {
      "activeMiB": 246.663574,
      "apps": 32,
      "firstMiB": 163.82373,
      "highestSampleMiB": 265.663574,
      "p95Ms": 1.667288,
      "p99Ms": 2.316016,
      "rounds": 4,
      "stack": "workerd",
      "warmMiB": 235.850098,
      "worstAppP95Ms": 1.929051
    },
    {
      "activeMiB": 767.529297,
      "apps": 128,
      "firstMiB": 448.262695,
      "highestSampleMiB": 844.293945,
      "p95Ms": 1.723784,
      "p99Ms": 2.409471,
      "rounds": 2,
      "stack": "workerd",
      "warmMiB": 715.143555,
      "worstAppP95Ms": 2.258468
    },
    {
      "activeMiB": 1467.049805,
      "apps": 256,
      "firstMiB": 826.060547,
      "highestSampleMiB": 1579.422363,
      "p95Ms": 1.574532,
      "p99Ms": 2.379849,
      "rounds": 2,
      "stack": "workerd",
      "warmMiB": 1353.518066,
      "worstAppP95Ms": 3.542784
    }
  ],
  "seconds": 60,
  "version": "0.7.0"
};
