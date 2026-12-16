---
root: ..
layout: default
title: "Documentation"
---
{% for group in site.data.nav offset:1 %}
## {{ group.section }}
{% for item in group.pages %}
- [{{ item.title }}]({{ page.root }}/{{ item.url }}){% if item.desc %} — {{ item.desc }}{% endif %}{% endfor %}
{% endfor %}
