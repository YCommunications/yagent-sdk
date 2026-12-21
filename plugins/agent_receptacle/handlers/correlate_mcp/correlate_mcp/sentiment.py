# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Two sentiment backends.

* LexiconSentiment — small curated word lists. Coverage is intentionally
  narrow ("rally", "delay", "lawsuit", "outage", …) — the goal is high
  precision on finance-relevant headlines, not natural-language fluency.
  Score is `(pos_hits - neg_hits) / max(1, pos_hits + neg_hits)`,
  saturated at ±1.
* FinBERTSentiment — ProsusAI/finbert via 🤗 transformers. Lazily
  loaded; the lexicon backend handles the first call while the model
  warms up on a background thread (so the first explain() returns
  quickly even with the heavy backend selected).
"""

from __future__ import annotations

import logging
import os
import re
import threading
from dataclasses import dataclass

log = logging.getLogger("correlate_mcp.sentiment")


@dataclass(frozen=True)
class Sentiment:
    polarity: str   # positive | negative | neutral
    score: float    # |score| in [0, 1]; sign matches polarity
    backend: str    # "lexicon" | "finbert"


_POS = {
    "rally", "surge", "soar", "beat", "beats", "record", "high", "highs",
    "approval", "approved", "upgrade", "raises", "raised", "bullish",
    "outperform", "rebound", "gain", "gains", "expand", "expansion",
    "launch", "launches", "partnership", "win", "wins", "growth",
    "strong", "exceed", "exceeds", "breakthrough", "etf", "inflows",
}
_NEG = {
    "drop", "crash", "plunge", "miss", "misses", "low", "lows", "denied",
    "downgrade", "cut", "cuts", "bearish", "underperform", "selloff",
    "loss", "losses", "warning", "warns", "halt", "halts", "lawsuit",
    "delay", "delays", "delayed", "investigation", "fraud", "outage",
    "hack", "hacked", "exploit", "fine", "fined", "outflows",
    "subpoena", "settles", "settle", "settlement",
}

_TOKEN_RE = re.compile(r"[a-z][a-z'-]*")


class LexiconSentiment:
    name = "lexicon"

    def score_text(self, text: str) -> Sentiment:
        toks = _TOKEN_RE.findall(text.lower())
        pos = sum(1 for t in toks if t in _POS)
        neg = sum(1 for t in toks if t in _NEG)
        total = pos + neg
        if total == 0:
            return Sentiment(polarity="neutral", score=0.0, backend=self.name)
        raw = (pos - neg) / total
        if raw > 0.15:
            polarity = "positive"
        elif raw < -0.15:
            polarity = "negative"
        else:
            polarity = "neutral"
        return Sentiment(polarity=polarity, score=abs(raw), backend=self.name)


class FinBERTSentiment:
    name = "finbert"

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._pipe = None
        self._error: Exception | None = None
        # Kick off model load in the background so the first request doesn't
        # eat the whole ~5s load latency.
        threading.Thread(target=self._load, daemon=True).start()

    def _load(self) -> None:
        try:
            from transformers import pipeline  # type: ignore
            log.info("loading FinBERT (ProsusAI/finbert) — first call may stall")
            pipe = pipeline(
                "text-classification",
                model="ProsusAI/finbert",
                top_k=None,
                device=-1,  # CPU
            )
            with self._lock:
                self._pipe = pipe
            log.info("FinBERT ready")
        except Exception as e:
            log.exception("FinBERT load failed; falling back to lexicon on each call")
            with self._lock:
                self._error = e

    def score_text(self, text: str) -> Sentiment:
        with self._lock:
            pipe, err = self._pipe, self._error
        if err is not None or pipe is None:
            # Either still loading or load failed — defer to lexicon so
            # the caller gets *something*. The 'backend' label exposes
            # this transparently.
            s = LexiconSentiment().score_text(text)
            return Sentiment(
                polarity=s.polarity, score=s.score,
                backend=f"lexicon-fallback({'loading' if err is None else 'load_failed'})",
            )
        try:
            results = pipe(text[:512])  # FinBERT max seq is 512
        except Exception as e:
            log.warning("finbert inference failed: %s", e)
            s = LexiconSentiment().score_text(text)
            return Sentiment(polarity=s.polarity, score=s.score,
                             backend="lexicon-fallback(inference_error)")
        # `pipeline(top_k=None)` returns a list-of-lists; flatten.
        scored = results[0] if results and isinstance(results[0], list) else results
        best = max(scored, key=lambda d: float(d.get("score", 0.0)))
        label = str(best.get("label", "")).lower()
        score = float(best.get("score", 0.0))
        if "positive" in label:
            polarity = "positive"
        elif "negative" in label:
            polarity = "negative"
        else:
            polarity = "neutral"
        return Sentiment(polarity=polarity, score=score, backend=self.name)


def get_sentiment() -> LexiconSentiment | FinBERTSentiment:
    name = os.environ.get("SENTIMENT_BACKEND", "lexicon").strip().lower()
    if name == "finbert":
        try:
            return FinBERTSentiment()
        except Exception as e:
            log.warning("FinBERT unavailable (%s); using lexicon", e)
            return LexiconSentiment()
    if name != "lexicon":
        log.warning("unknown SENTIMENT_BACKEND '%s'; using lexicon", name)
    return LexiconSentiment()
