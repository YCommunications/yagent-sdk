# Using y-news from your phone

Send `/ynews` followed by a question, or send `/bind ynews` once and then ask
in plain text. The model behind the LLM bridge picks the right y-news tools,
reads the stored news and answers in English. The
[y-news README](../README.md) covers setup and lists every tool.

## What you can ask

**Headlines and sources**
- "What's the top international news right now?"
- "Show me the latest headlines from Spanish-language sources."
- "Which news sources are you monitoring, and are they all healthy?"

**Search**
- "Has there been any news about the Strait of Hormuz this week?"
- "Find stories about semiconductor export controls since Monday."

**One story in depth**
- "Walk me through the timeline of this story."
- "Which outlets reported this, and did their accounts differ?"

**Digests**
- "Give me a digest of today's news."
- "Summarize this week's top stories by topic."

**Alerts**
- "Alert me about the Iran war."
- "Watch the US–China trade talks, but only if it's a big story."
- "Follow anything about OPEC for the next 48 hours."
- "What subjects am I following?"
- "Stop alerting me about the elections."

**Events and forecasts**
- "How are the events in this conflict connected?"
- "What is likely to happen next in the Middle East?"
- "How accurate have your forecasts been?"

**Looking back**
- "What did we know about this story yesterday morning?"
- "Give me the digest as it looked last Friday evening."

## What to expect

- **Sources.** Every story comes with its source, link, date and original
  title. Summaries are in English; a story that couldn't be translated is
  marked untranslated.
- **One story, many outlets.** Reports of the same event in different
  languages are grouped into one story. Ask who reported it to see them all.
- **Only significant news.** Routine items are filtered out. Each story is
  graded `info`, `warning` or `critical`, and an alert can be limited to the
  higher grades.
- **Alerts.** You get one alert when a story matches, and another only if it
  reports a new development or grows in severity or coverage.
- **Delays.** Feeds are checked every 5 minutes. If the model is unavailable,
  summaries and alerts wait for it for up to 24 hours.
- **How far back.** By default, articles are kept for 7 days and summaries for
  180 days.
- **Forecasts.** Each one is a probability that is later checked against what
  happened. They need weeks of collected events; until then they stay close to
  the base rate.
- **Limits.** y-news only reports what its sources published.

For better answers, name a time window ("today", "since Monday"), and say
"alert me about…" when you want to follow a subject rather than ask once.
