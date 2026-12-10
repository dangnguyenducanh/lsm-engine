#!/usr/bin/env bash
# Usage: scripts/model_campaign.sh   (step-1 acceptance: 1000 seeds asan, then 100 seeds tsan)
cd "$(dirname "$0")/.."
scripts/run_model.sh asan 1000 && scripts/run_model.sh tsan 100
