-- Read-only CE sampler. Set modelVtable from a confirmed live model, not an old VA.
-- Usage in CE Lua: geometryModelVtable = getAddress('Nioh3.exe') + 0x38F78F0
-- Then run this file. The example RVA is build-specific.
local vt = assert(geometryModelVtable, 'set geometryModelVtable first')
local pattern = {}
for i=0,7 do pattern[#pattern+1] = string.format('%02X', (vt >> (8*i)) & 255) end
local hits = assert(AOBScan(table.concat(pattern,' '), '+W-C', 1, '10'), 'no models')
local models, packets = 0, 0
local bins, lines = {}, {}
local ranges = {}
local function q(a) return readQword(a) or 0 end
local function u(a) return readInteger(a) or 0 end
-- First matching group in the tag builder. Part +0x0C is not materialIndex (+0x18).
local function groupTag(m,j)
  local data=q(q(m+8)+8)
  local parts,groups=q(data+0x88),q(m+0x108)
  if parts<=0 or groups<=0 or u(parts)~=u(m+0x15C) then return end
  local part=q(parts+8+j*8)
  local names,lists,n=q(groups+8),q(groups+16),u(groups+32)
  if part<=0 or names<=0 or lists<=0 or n>512 then return end
  local member=readInteger(part+12)
  if not member then return end
  for i=0,n-1 do
    local list=q(lists+i*8)
    local size=readSmallInteger(list)
    if list<=0 or not size or size>4096 then return end
    for k=1,size do
      if readSmallInteger(list+2*k)==member then return readInteger(names+4*i) end
    end
  end
end
local verified,missing,different=0,0,0
-- Only compare simple, single-stream indexed packets. Resource + GPU address
-- distinguishes separate allocations, not whether their contents are equal.
local function track(key, binding, obj, p, vb, ib)
  local r = ranges[key] or {binding=binding,quad=true}
  ranges[key] = r
  if r.binding~=binding then r.multiple=true end
  local vslot, islot = q(obj+0x10), q(obj)
  local flags, sel = u(p+12), u(p+16)
  if u(p+24)~=4 or u(p+32)~=6 or u(vb+88)~=128 or u(ib+72)~=12 then r.quad=false end
  if u(vslot+4)~=0x14F or u(islot+4)~=0x14D or (flags>>27)~=16 or
     (sel & 0xFFF0)~=0x1000 or vb<=0 or ib<=0 or not readQword(vb+0x50) or
     q(vb+16)<=0 or q(ib+16)<=0 or q(vb+64)<=0 or q(ib+64)<=0 then
    r.unknown=true
    return
  end
  local v=string.format('%X:%X',q(vb+16),q(vb+64)+q(vb+80))
  local i=string.format('%X:%X',q(ib+16),q(ib+64))
  if r.v and r.v~=v then r.varyV=true end
  if r.i and r.i~=i then r.varyI=true end
  r.v,r.i=v,i
end
local function add(label, key, shape, binding)
  local b = bins[label] or {keys=0, shapes=0, bindings=0}
  bins[label] = b
  local first = b[key]
  if not first then
    b[key] = {shape=shape, binding=binding}
    b.keys = b.keys + 1
  else
    if first.shape ~= shape and not first.s then first.s=true; b.shapes=b.shapes+1 end
    if first.binding ~= binding and not first.b then first.b=true; b.bindings=b.bindings+1 end
  end
end
local function inspect(m)
  local base, n, names = q(m+0xF8), u(m+0x15C), q(m+0x160)
  if base<=0 or names<=0 or n<1 or n>=512 or not readInteger(names) then return end
  models = models+1
  local tags = {}
  for j=0,n-1 do tags[j+1]=string.format('%08X',u(names+j*4)) end
  local meta = string.format('%08X-%08X-%08X',u(m+0x224),u(m+0x228),u(m+0x22C))
  local group = table.concat(tags,'-')
  local raw=q(q(m+8)+8)
  local words={}
  if raw>0 then
    for z=0,7 do words[#words+1]=string.format('%08X',u(raw+32+4*z)) end
  end
  local rawSig=table.concat(words,',')
  for j=0,n-1 do
    local tag=groupTag(m,j)
    if not tag then missing=missing+1
    elseif tag==readInteger(names+j*4) then verified=verified+1
    else different=different+1 end
    local obj = base+j*0x98
    local slot = q(obj+0x58)
    local data, num = q(slot+8), u(slot+4)>>8
    -- First stream/IB only. Not authoritative for multi-selector packets.
    local vb, ib = q(q(q(obj+0x10)+8)), q(q(q(obj)+8))
    if num>0 and num<128 and data>0 then
      local sizes = string.format('%X:%X',u(vb+0x58),u(ib+0x48))
      for k=0,num-1 do
        local p = data+64*k
        local count, start = u(p+0x20), u(p+0x1C)
        local key = string.format('%s:%d:%d',tags[j+1],j,k)
        local shape = string.format('%d:%d:',count,start)..sizes
        local binding = string.format('%X:%X:%d:%d',vb,ib,count,start)
        local combined = key..'/'..meta..'/'..group
        add('tag', key, shape, binding)
        add('tag+meta+group', combined, shape, binding)
        add('tag+meta+group+sizes', combined..'/'..sizes, shape, binding)
        if raw>0 then
          local rawKey=key..'/'..rawSig..'/'..group..'/'..sizes
          add('tag+raw+group+sizes',rawKey,shape,binding)
          -- Report the default selector population separately; count is not a key field.
          if count>=64 then add('tag+raw+group+sizes (>=64)',rawKey,shape,binding) end
        end
        track(combined..'/'..sizes,binding,obj,p,vb,ib)
        packets=packets+1
        -- Counts select report lines only; they are not part of any lookup key.
        if count==468 or count==9834 or count==48648 or tags[j+1]=='75761A2A' or tags[j+1]=='5DE970F4' then
          lines[#lines+1]=string.format('%X %s %s %s %s',m,key,meta,binding,sizes)
        end
      end
    end
  end
end
for i=0,hits.Count-1 do inspect(tonumber(hits[i],16)) end
hits.destroy()
local counts={unknown=0,sameBase=0,vbOnly=0,ibOnly=0,both=0,quad=0,other=0}
for _,r in pairs(ranges) do
  if r.multiple then
    if r.quad then counts.quad=counts.quad+1 else counts.other=counts.other+1 end
    local kind=r.unknown and 'unknown' or (r.varyV and r.varyI and 'both') or
               (r.varyV and 'vbOnly') or (r.varyI and 'ibOnly') or 'sameBase'
    counts[kind]=counts[kind]+1
  end
end
lines[#lines+1]=string.format('group tags: verified=%d unresolved=%d different=%d',verified,missing,different)
lines[#lines+1]=string.format('multi-binding shapes: 4v6i_128B12B=%d other=%d',counts.quad,counts.other)
lines[#lines+1]=string.format('multi-binding bases: same=%d vbOnly=%d ibOnly=%d both=%d unknown=%d',
  counts.sameBase,counts.vbOnly,counts.ibOnly,counts.both,counts.unknown)
for label,b in pairs(bins) do
  lines[#lines+1]=string.format('%s keys=%d shapeConflicts=%d bindingConflicts=%d',label,b.keys,b.shapes,b.bindings)
end
local result=string.format('models=%d packets=%d\n',models,packets)..table.concat(lines,'\n')
print(result)
return result
