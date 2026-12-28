# LLM Inference Gateway

The gateway forwards OpenAI-compatible `POST /v1/chat/completions` and Anthropic-compatible `POST /v1/messages` to one vLLM backend. Each request keeps its path, and the gateway relays the backend's HTTP response bytes, including JSON and SSE. Both routes share a configurable number of upstream slots (default 3) and a configurable FIFO queue (default 9) for additional authenticated requests after their bodies arrive. A request that finds all execution slots and all configured waiting positions occupied receives HTTP 429.

## Build and run

From the repository root:

```bash
mkdir -p build
g++ -std=c++20 -O2 -Wall -Wextra -Werror -pthread gateway/main.cpp -o build/llm_gateway
```

Set the keys as described below, then run `./build/llm_gateway 127.0.0.1 8080 8000`. Replace the loopback address if vLLM runs on a different host. The gateway listens on all IPv4 interfaces. The listen and vLLM ports are optional and default to 8080 and 8000 respectively. Set `LLM_GATEWAY_MAX_INFLIGHT` to a positive integer (1–65535), default 3. The optional fourth argument overrides this environment variable. Invalid or empty values fail startup. Configure the value before starting the process; changes require a restart. Set `LLM_GATEWAY_QUEUE_CAPACITY` to configure waiting positions (positive integer 1–65535, default 9; deployed configuration 30). Restart to apply changes.

Set `LLM_GATEWAY_API_KEYS` in the gateway process environment before starting it. Supply a comma-separated list of API keys, for example one per agent. Startup fails if the variable is missing, empty, or contains an invalid entry. The gateway reads keys from that variable at startup. Either `Authorization: Bearer <key>` or `x-api-key: <key>` can authenticate either route. If both are present, a match in either header is sufficient. Requests without a matching key receive HTTP 401 and `WWW-Authenticate: Bearer`.

The gateway omits `Authorization` from upstream requests and forwards any supplied `x-api-key` and `anthropic-version` headers as received, including when a Bearer token authenticated the request. Use a trusted vLLM backend when clients send keys in `x-api-key`.

With an agent key already available in the shell as `GATEWAY_KEY`:

```bash
curl -N http://127.0.0.1:8080/v1/chat/completions \
  -H "Authorization: Bearer ${GATEWAY_KEY}" \
  -H 'Content-Type: application/json' \
  -d '{"model":"your-model","messages":[{"role":"user","content":"Hello"}],"stream":true}'
```

For an Anthropic-compatible request:

```bash
curl -N http://127.0.0.1:8080/v1/messages \
  -H "x-api-key: ${GATEWAY_KEY}" \
  -H 'anthropic-version: 2023-06-01' \
  -H 'Content-Type: application/json' \
  -d '{"model":"your-model","max_tokens":128,"messages":[{"role":"user","content":"Hello"}],"stream":true}'
```

The gateway serves plain HTTP. Use an HTTPS reverse proxy when agents connect over an untrusted network. The request body limit is 8 MiB. Send a `Content-Length` header for bodies.

## Timeouts

Timeout variables take positive integer milliseconds, up to 86,400,000.

| Environment variable | Default | Deadline |
| --- | ---: | --- |
| `LLM_GATEWAY_QUEUE_TIMEOUT_MS` | 60,000 | Maximum wait for the inference slot once the request body has arrived. |
| `LLM_GATEWAY_TOTAL_TIMEOUT_MS` | 300,000 | Starts when the full authenticated request is ready and covers queueing, upstream work, and response relay. |
| `LLM_GATEWAY_FIRST_BYTE_TIMEOUT_MS` | 30,000 | Starts when the inference slot is acquired and covers connect, upload to vLLM, and waiting for its first response byte. |
| `LLM_GATEWAY_CLIENT_TIMEOUT_MS` | 15,000 | Time to read the client request from acceptance, and the time allowed to write each response chunk to the client. |

Client upload timeout returns HTTP 408. Queue, total, and first-byte timeouts return HTTP 504 if the response has yet to start. A timeout during relay closes the connection, so clients should handle an incomplete response or SSE stream. Clients must keep both directions of the socket open while waiting for a response. A client write-side shutdown releases its queue position or closes its upstream connection. Cancellation of generation after an upstream connection closes is handled by vLLM.

## Health and metrics

The gateway probes vLLM `GET /health` at startup and every five seconds, with a two-second deadline per probe. The probe runs independently of inference traffic. `GET /healthz` and `GET /health` return the cached status. They return HTTP 200 after a successful probe and HTTP 503 while checking at startup or when the last probe failed.

`GET /metrics` serves Prometheus text format. Health and metrics require no credentials and use no inference slots.

| Metric | Meaning |
| --- | --- |
| `llm_gateway_inflight` | Number of active inference relays, from 0 to the configured maximum. |
| `llm_gateway_max_inflight` | Configured execution concurrency limit. |
| `llm_gateway_queue_depth` | Number of queued requests. |
| `llm_gateway_queue_capacity` | Configured waiting queue limit (default 9). |
| `llm_gateway_backend_up` | 1 if the most recent health probe succeeded, otherwise 0. |
| `llm_gateway_requests_total{outcome="…"}` | Counters for relay completions, rejected or malformed requests, timeouts, client disconnects during queue or relay, and upstream failures. A relayed HTTP error from vLLM counts as a completed relay. |

## Mock integration tests

After the CMake build, run `python3 test/gateway_concurrency.py` and `python3 test/monitor_integration.py` from the repository root. The tests start their own gateway and mock backend on temporary ports.

## systemd

The examples are [gateway.env.example](../config/gateway.env.example) and [llm-gateway.service.example](../config/llm-gateway.service.example).

Install the binary at `/opt/llm-gateway/llm_gateway` and create the unprivileged `llm-gateway` system user and group used by the unit. Copy the environment example to `/etc/llm-gateway/gateway.env`, replace the placeholder keys, and make the deployed environment file readable only by root (mode 0600). systemd loads it and passes the variables to the gateway.

Install the unit example as `/etc/systemd/system/llm-gateway.service` and update `ExecStart` with the backend address. Enable and start the gateway with:

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now llm-gateway.service
```

Apply environment changes by restarting the gateway service.
