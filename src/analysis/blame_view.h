// SPDX-License-Identifier: MIT
#ifndef CALLWEAVE_BLAME_VIEW_H
#define CALLWEAVE_BLAME_VIEW_H

/* Kept separate from the sequence renderer: this is a capture-wide analysis,
 * not another representation of the currently selected operation. */
static const char cw_blame_view_script[] =
    "function blameNode(tag,text,cls){const n=document.createElement(tag);"
    "if(text!==undefined)n.textContent=text;if(cls)n.className=cls;return n}"
    "function renderBlame(){const root=$('blame-content');root.replaceChildren();"
    "if(!blameReport){root.appendChild(blameNode('p','Not enabled. Capture with --blame and --libuv, --libevent, or --epoll --epoll-callback. Generic async chains and io_uring are not attributed in this version.'));return}"
    "const b=blameReport,cs=b.callbacks,ranked=cs.filter(c=>c.impact_ns>0).sort((a,z)=>z.impact_ns-a.impact_ns);"
    "const cards=blameNode('div',undefined,'cards');"
    "[['Affected callbacks',b.affected_callbacks],['Observed blocking overlap',exact(b.explained_ns)],"
    "['Unexplained dispatch wait',exact(b.unexplained_ns)]].forEach(([k,v])=>{const card=blameNode('div',undefined,'card');"
    "card.append(blameNode('span',k),blameNode('strong',String(v)));cards.appendChild(card)});root.appendChild(cards);"
    "root.appendChild(blameNode('p','Capture-wide: '+b.retained+' retained ready-matched completed callbacks; not limited to the operation selected above. '+"
    "'Omitted: '+b.omitted+'; ring drops: '+b.transport_dropped+'; unmatched entries: '+b.unmatched+'; depth overflow: '+b.depth_overflow+'; invalid: '+b.invalid+'.'));"
    "if(!b.kernel_counters_available)root.appendChild(blameNode('p','Kernel coverage counters unavailable: displayed zero drop/unmatched counts mean unknown.'));"
    "root.appendChild(blameNode('p','Nested/overlapping callbacks excluded as blockers: '+b.overlapping_callbacks+'. '+"
    "'Only observed dispatch wait is explained. Unobserved callbacks, timers without FD correlation, open calls, and pre-readiness delay are outside this analysis. Absence of edges does not prove absence of contention.'));"
    "if(!ranked.length){root.appendChild(blameNode('p','No same-thread blocking overlap was retained.'));return}"
    "const field=blameNode('label',undefined,'field'),select=blameNode('select');"
    "select.setAttribute('aria-label','Blocking callback invocation');field.append(blameNode('span','Blocking callback invocation — ranked by summed victim overlap'),select);"
    "ranked.forEach(c=>{const o=blameNode('option','#'+(c.id+1)+' '+c.name+' · '+c.victims+' victims · '+exact(c.impact_ns));o.value=c.id;select.appendChild(o)});"
    "root.appendChild(field);const graph=blameNode('div');root.appendChild(graph);"
    "function show(id){graph.replaceChildren();const c=cs.find(x=>x.id===id),edges=b.edges.filter(e=>e.blocker===id).sort((a,z)=>z.overlap_ns-a.overlap_ns);"
    "const layout=blameNode('div',undefined,'blame-graph'),source=blameNode('div',undefined,'blame-source');"
    "source.append(blameNode('span','OBSERVED BLOCKER','eyebrow'),blameNode('h3',c.name),"
    "blameNode('p','Invocation #'+(c.id+1)+' · PID '+c.pid+' / TID '+c.tid+' · fd='+c.fd),"
    "blameNode('p','Execution: '+exact(c.duration_ns)),blameNode('p','Victims: '+c.victims+' · summed overlap: '+exact(c.impact_ns)),"
    "blameNode('p','Amplification: '+(c.impact_ns/c.duration_ns).toFixed(2)+'×'));"
    "const victims=blameNode('div',undefined,'blame-victims');"
    "edges.slice(0,50).forEach(e=>{const v=cs.find(x=>x.id===e.victim),row=blameNode('div',undefined,'blame-victim');"
    "row.append(blameNode('span','→','blame-arrow'),blameNode('h3','#'+(v.id+1)+' '+v.name),"
    "blameNode('p','PID '+v.pid+' / TID '+v.tid+' · fd='+v.fd+' · key='+v.key));"
    "const track=blameNode('div',undefined,'blame-track'),fill=blameNode('div',undefined,'blame-fill');"
    "fill.style.width=(100*e.overlap_ns/v.wait_ns)+'%';track.appendChild(fill);row.appendChild(track);"
    "row.appendChild(blameNode('p',exact(e.overlap_ns)+' overlap / '+exact(v.wait_ns)+' dispatch wait ('+(100*e.overlap_ns/v.wait_ns).toFixed(1)+'%)'));"
    "const lo=BigInt(c.start_ns)>BigInt(v.ready_ns)?BigInt(c.start_ns):BigInt(v.ready_ns),"
    "hi=BigInt(c.end_ns)<BigInt(v.start_ns)?BigInt(c.end_ns):BigInt(v.start_ns);"
    "row.appendChild(blameNode('p','Evidence: ready +'+exact(Number(lo-BigInt(v.ready_ns)))+' to +'+exact(Number(hi-BigInt(v.ready_ns)))+' while this callback occupied the same thread.'));"
    "victims.appendChild(row)});layout.append(source,victims);graph.appendChild(layout);"
    "if(c.victims>Math.min(50,edges.length))graph.appendChild(blameNode('p','Showing '+Math.min(50,edges.length)+' of '+c.victims+' victims. JSON retains up to 32,768 edges; summaries include all overlaps among retained callbacks.'));"
    "graph.appendChild(blameNode('p','Amplification = summed victim overlap / blocker execution. Multiple victims can wait simultaneously, so it may exceed 1×. It is not CPU utilization or a prediction of speedup.'));}"
    "select.value=ranked[0].id;select.onchange=()=>show(Number(select.value));show(ranked[0].id);"
    "if(b.omitted_edges)root.appendChild(blameNode('p','Edge storage limit reached: '+b.omitted_edges+' edges omitted. Higher-impact blockers receive priority; every blocker retains at least one evidence edge. Aggregate totals include all overlaps.'));}\n";

#endif
