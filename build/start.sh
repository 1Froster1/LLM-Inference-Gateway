cd ~/桌面/vllm/LLM-Inference-Gateway

set -a
source config/gateway.env
set +a

#nohup ./build/test/llm_gateway 127.0.0.1 8080 8000 \
#  > /tmp/llm_gateway.log 2>&1 &

./build/test/llm_gateway 127.0.0.1 8080 8000
