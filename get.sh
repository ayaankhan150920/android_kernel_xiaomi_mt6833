set -e
T=$(curl -sS -m 30 --retry 3 -X POST -d '' https://api.gofile.io/accounts | python3 -c 'import json,sys;print(json.load(sys.stdin)["data"]["token"])')
W=$(curl -sS -m 30 --retry 3 https://gofile.io/dist/js/config.js https://gofile.io/dist/js/global.js 2>/dev/null | grep -oE '(wt|websiteToken)"? *[:=] *"[^"]+"' | head -1 | grep -oE '"[^"]+"$' | tr -d '"'); echo "wt=${W:-none}"; W=${W:-4fd6sg89d7s6}
curl -sS -m 30 --retry 3 -H "Authorization: Bearer $T" -H "X-Website-Token: $W" "https://api.gofile.io/contents/$1?wt=$W" > c.json; cut -c1-500 c.json; echo
L=$(python3 -c 'import json;print([c["link"] for c in json.load(open("c.json"))["data"]["children"].values() if c["name"].endswith(".zip")][0])')
curl -sSL --retry 5 -H "Cookie: accountToken=$T" -o rom.zip "$L"; ls -l rom.zip; md5sum rom.zip
