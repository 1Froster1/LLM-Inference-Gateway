set -a
source config/gateway.env
set +a

./build/test/llm_gateway 172.24.13.238 8080 8000
