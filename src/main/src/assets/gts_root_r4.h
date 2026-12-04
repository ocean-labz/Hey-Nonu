/**
 * gts_root_r4.h — Pinned root CA for direct OpenAI API calls (speech-to-text).
 *
 * GTS Root R4: the Google Trust Services root that signs the api.openai.com
 * production certificate (chain: GTS Root R4 → WE1 → api.openai.com, verified
 * against the live chain with openssl; the PEM below is the canonical GTS Root
 * R4 published at pki.goog). Embedded so the device can transcribe speech
 * directly via api.openai.com when the LAN AI-bridge (/asr) is unreachable —
 * the deployed backend has no synchronous STT endpoint for devices.
 *
 * Source: https://pki.goog/repo/certs/gtsr4.pem
 * Valid:  2016-06-22 → 2036-06-22 (ECDSA P-384 root)
 * SHA-256 fingerprint:
 *   34:9D:FA:40:58:C5:E2:63:12:3B:39:8A:E7:95:57:3C:4E:13:13:C8:
 *   3F:E6:8F:93:55:6C:D5:E8:03:1B:3C:7D
 *
 * If OpenAI ever switches to a different CA, replace this PEM.
 */
#pragma once

#define GTS_ROOT_R4_PEM \
"-----BEGIN CERTIFICATE-----\n" \
"MIICCTCCAY6gAwIBAgINAgPlwGjvYxqccpBQUjAKBggqhkjOPQQDAzBHMQswCQYD\n" \
"VQQGEwJVUzEiMCAGA1UEChMZR29vZ2xlIFRydXN0IFNlcnZpY2VzIExMQzEUMBIG\n" \
"A1UEAxMLR1RTIFJvb3QgUjQwHhcNMTYwNjIyMDAwMDAwWhcNMzYwNjIyMDAwMDAw\n" \
"WjBHMQswCQYDVQQGEwJVUzEiMCAGA1UEChMZR29vZ2xlIFRydXN0IFNlcnZpY2Vz\n" \
"IExMQzEUMBIGA1UEAxMLR1RTIFJvb3QgUjQwdjAQBgcqhkjOPQIBBgUrgQQAIgNi\n" \
"AATzdHOnaItgrkO4NcWBMHtLSZ37wWHO5t5GvWvVYRg1rkDdc/eJkTBa6zzuhXyi\n" \
"QHY7qca4R9gq55KRanPpsXI5nymfopjTX15YhmUPoYRlBtHci8nHc8iMai/lxKvR\n" \
"HYqjQjBAMA4GA1UdDwEB/wQEAwIBhjAPBgNVHRMBAf8EBTADAQH/MB0GA1UdDgQW\n" \
"BBSATNbrdP9JNqPV2Py1PsVq8JQdjDAKBggqhkjOPQQDAwNpADBmAjEA6ED/g94D\n" \
"9J+uHXqnLrmvT/aDHQ4thQEd0dlq7A/Cr8deVl5c1RxYIigL9zC2L7F8AjEA8GE8\n" \
"p/SgguMh1YQdc4acLa/KNJvxn7kjNuK8YAOdgLOaVsjh4rsUecrNIdSUtUlD\n" \
"-----END CERTIFICATE-----\n"
