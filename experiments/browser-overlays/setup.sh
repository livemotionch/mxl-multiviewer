#!/bin/bash
# Creates the MXL root, the source domain and routes.json for 16 inputs.
set -e
ROOT=/dev/shm/mxl
mkdir -p $ROOT/src ~/mvstate
echo '{"id":"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa","label":"src"}' > $ROOT/src/domain_def.json
echo '{"urn:x-mxl:option:history_duration/v1.0":200000000}' > $ROOT/src/options.json
python3 - <<'PY'
import json, os
r=[]
for n in range(1,17):
    r.append({"input":n,"video":True,"enable":True,"domain_id":"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa","flow_id":"11111111-0000-4000-8000-%012d"%n,"sender_id":""})
    r.append({"input":n,"video":False,"enable":True,"domain_id":"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa","flow_id":"22222222-0000-4000-8000-%012d"%n,"sender_id":""})
json.dump({"routes":r}, open(os.path.expanduser("~/mvstate/routes.json"),"w"))
PY
