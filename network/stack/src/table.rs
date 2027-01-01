// Compiled for each IP version. Parse and validate the whole update before
// modifying any Netstack3 tables. IDs stay live across rule replacements.
impl Routing<I> {
    pub(super) fn apply(
        &mut self,
        stack: &mut Stack,
        lo: &Device,
        eth: Option<Device>,
        rows: &[Record],
        change: &Record,
        delete: bool,
    ) -> Result<()> {
        let mut routes = BTreeMap::<u32, Vec<_>>::new();
        let mut rules = vec![];
        let mut connected = vec![];
        let mut generation = Generation::initial();
        for row in rows.iter().filter(|r| r.body[0] == FAMILY) {
            let b = &row.body;
            if row.kind == NEWADDR {
                let attrs = Attributes::parse(&b[8..])?;
                let flags = attrs.number(8, b[2] as u32)?;
                if FAMILY == 2 && word(&b[4..]) == 2 && flags & 0x200 == 0 && b[1] != 0 {
                    let address = ip(attrs.get(2).ok_or(EINVAL)?)?;
                    let entry = Entry {
                        device: eth.clone().ok_or(ENODEV)?,
                        subnet: Subnet::from_host(address, b[1]).map_err(|_| EINVAL)?,
                        gateway: None,
                        metric: Metric::ExplicitMetric(RawMetric(0)),
                        route_preference: RoutePreference::Medium,
                    };
                    connected.push(entry.with_generation(generation));
                    generation = generation.next();
                }
                continue;
            }
            let a = Attributes::parse(&b[12..])?;
            let table = a.number(15, b[4] as u32)?;
            if row.kind == NEWROUTE {
                if !matches!(b[7], 1 | 2) {
                    return Err(EOPNOTSUPP);
                }
                let addr = a
                    .get(1)
                    .map(ip)
                    .transpose()?
                    .unwrap_or(I::UNSPECIFIED_ADDRESS);
                let subnet = Subnet::new(addr, b[1]).map_err(|_| EINVAL)?;
                let gateway = a.get(5).map(ip).transpose()?.and_then(SpecifiedAddr::new);
                let device = match a.number(4, 0)? {
                    1 => lo.clone(),
                    2 => eth.clone().ok_or(ENODEV)?,
                    _ => return Err(ENODEV),
                };
                let entry = Entry {
                    device,
                    subnet,
                    gateway,
                    metric: Metric::ExplicitMetric(RawMetric(a.number(6, 0)?)),
                    route_preference: RoutePreference::Medium,
                };
                routes
                    .entry(table)
                    .or_default()
                    .push(entry.with_generation(generation));
                generation = generation.next();
            } else {
                if !matches!(b[7], 1 | 7 | 8) || b[1] != 0 {
                    return Err(EOPNOTSUPP);
                }
                let mut matcher = RuleMatcher::match_all_packets();
                if b[2] != 0 {
                    let source = ip(a.get(2).ok_or(EINVAL)?)?;
                    matcher.source_address_matcher = Some(SubnetMatcher(
                        Subnet::new(source, b[2]).map_err(|_| EINVAL)?,
                    ));
                }
                let input = a.name(3)?;
                let output = a.name(17)?;
                if input.as_deref() == Some("lo") || output.is_some() {
                    matcher.traffic_origin_matcher = Some(TrafficOriginMatcher::Local {
                        bound_device_matcher: output
                            .map(|name| BoundInterfaceMatcher::Bound(InterfaceMatcher::Name(name))),
                    });
                } else if input.is_some() {
                    return Err(EOPNOTSUPP);
                }
                matcher.mark_matchers = marks(&a, word(&b[8..]) & 2 != 0)?;
                let lookup = if b[7] == 1 {
                    routes.entry(table).or_default();
                    Some(table)
                } else {
                    None
                };
                rules.push((a.number(6, 0)?, matcher, lookup));
            }
        }
        if change.kind == NEWADDR {
            let b = &change.body;
            let a = Attributes::parse(&b[8..])?;
            let address = ip(a.get(2).or(a.get(1)).ok_or(EINVAL)?)?;
            let device = match word(&b[4..]) {
                1 => lo.clone(),
                2 => eth.ok_or(ENODEV)?,
                _ => return Err(ENODEV),
            };
            let mut api = stack.api().device_ip::<I>();
            if delete {
                let _ = api
                    .del_ip_addr(&device, SpecifiedAddr::new(address).ok_or(EINVAL)?)
                    .map_err(|_| EADDRNOTAVAIL)?;
            } else {
                api.add_ip_addr_subnet(
                    &device,
                    AddrSubnet::new(address, b[1]).map_err(|_| EINVAL)?,
                )
                .map_err(|_| EADDRNOTAVAIL)?;
            }
        }
        let mut api = stack.api().routes::<I>();
        self.tables
            .entry(254)
            .or_insert_with(|| api.main_table_id());
        routes.entry(254).or_default();
        let obsolete: Vec<_> = self
            .tables
            .keys()
            .filter(|k| !routes.contains_key(k))
            .copied()
            .collect();
        for (id, list) in routes {
            let table = self.tables.entry(id).or_insert_with(|| api.new_table(()));
            api.set_routes(table, list);
        }
        rules.sort_by_key(|r| r.0);
        // SO_BINDTODEVICE can resolve a directly attached peer while netd is
        // installing policy tables. Never use another interface or a gateway
        // for this fallback. Specific rules retain precedence.
        let direct = self.connected.get_or_insert_with(|| api.new_table(()));
        api.set_routes(direct, connected);
        let mut compiled = vec![];
        let mut bound = RuleMatcher::match_all_packets();
        bound.traffic_origin_matcher = Some(TrafficOriginMatcher::Local {
            bound_device_matcher: Some(BoundInterfaceMatcher::Bound(InterfaceMatcher::Name(
                "eth0".into(),
            ))),
        });
        let mut fallback = Some(Rule {
            matcher: bound,
            action: RuleAction::Lookup(direct.clone()),
        });
        for (_, matcher, lookup) in rules {
            if lookup.is_none() && matcher == RuleMatcher::match_all_packets() {
                compiled.extend(fallback.take());
            }
            compiled.push(Rule {
                matcher,
                action: lookup.map_or(RuleAction::Unreachable, |id| {
                    RuleAction::Lookup(self.tables[&id].clone())
                }),
            });
        }
        compiled.extend(fallback);
        api.set_rules(compiled);
        for id in obsolete {
            let _ = api.remove_table(self.tables.remove(&id).unwrap());
        }
        Ok(())
    }
}
