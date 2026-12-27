# Needs a server with requirepass, and the runner's --password set to it.
# Skipped without --password, inside a namespace and in cluster mode, because
# namespaces cannot be managed then.
start_server {tags {"namespace"}} {
    if {$::password eq {} || $::cluster_mode ||
        [r namespace current] ne {default}} {
        test {Namespace tests are skipped without the server's password} {} {}
    } else {
        # A connection of its own that has not logged in.
        proc plain_client {} {
            set password $::password
            set ::password {}
            set client [redis $::host $::port 0 $::tls]
            set ::password $password
            return $client
        }

        # A connection that has logged in with a namespace's token.
        proc tenant_client {token} {
            set client [plain_client]
            assert_equal {OK} [$client auth $token]
            return $client
        }

        # Adds a namespace, replacing one that an earlier run left behind.
        proc fresh_namespace {name} {
            catch {r namespace del $name}
            return [r namespace add $name]
        }

        foreach how {refresh del} {
            test "NAMESPACE $how ends the login of an open connection" {
                set client [tenant_client [fresh_namespace ns-$how]]
                r set admin:key admin
                assert_equal "ns-$how" [$client namespace current]
                assert_equal {OK} [$client set tenant:key 1]

                r namespace $how ns-$how

                assert_error {NOAUTH*} {$client get admin:key}
                assert_error {NOAUTH*} {$client set admin:key tenant}
                assert_error {NOAUTH*} {$client namespace get *}
                assert_equal {admin} [r get admin:key]

                # The client may log in again on the same connection.
                assert_equal {OK} [$client auth [fresh_namespace ns-again]]
                assert_equal {ns-again} [$client namespace current]
                assert_equal {} [$client get tenant:key]
                $client close
            }

            test "NAMESPACE $how drops what an open connection has queued" {
                set client [tenant_client [fresh_namespace ns-$how]]
                r del admin:queued
                $client multi
                assert_equal {QUEUED} [$client set admin:queued 1]
                r namespace $how ns-$how

                assert_error {NOAUTH*} {$client exec}
                assert_equal {OK} [$client auth [fresh_namespace ns-again]]
                assert_error {ERR*} {$client exec}
                assert_equal {} [$client get admin:queued]
                assert_equal {} [r get admin:queued]
                $client close
            }

            test "NAMESPACE $how aborts an open transaction" {
                set client [tenant_client [fresh_namespace ns-$how]]
                $client begin
                assert_equal {OK} [$client set tenant:open 1]
                r namespace $how ns-$how

                assert_error {NOAUTH*} {$client commit}
                assert_equal {OK} [$client auth [fresh_namespace ns-again]]
                assert_error {*COMMIT without BEGIN*} {$client commit}
                $client close
            }
        }

        test {NAMESPACE refresh keeps the data and only accepts the new token} {
            set old [fresh_namespace ns-token]
            set client [tenant_client $old]
            $client set tenant:key kept
            set new [r namespace refresh ns-token]
            $client close

            set client [plain_client]
            assert_error {WRONGPASS*} {$client auth $old}
            assert_error {NOAUTH*} {$client get tenant:key}
            assert_equal {OK} [$client auth $new]
            assert_equal {kept} [$client get tenant:key]
            $client close
        }

        test {NAMESPACE del does not affect the connections of others} {
            set other [tenant_client [fresh_namespace ns-other]]
            $other set key other
            set client [tenant_client [fresh_namespace ns-gone]]
            r namespace del ns-gone
            assert_error {NOAUTH*} {$client ping}
            assert_equal {other} [$other get key]
            $client close
            $other close
        }

        test {FLUSHDB of a namespace reaches its other connections} {
            set token [fresh_namespace ns-flush]
            set one [tenant_client $token]
            set two [tenant_client $token]
            $one set key 1
            r set key admin
            assert_equal {1} [$two get key]
            $one flushdb
            assert_equal {} [$two get key]
            $two set key 2
            assert_equal {2} [$one get key]
            assert_equal {admin} [r get key]
            $one close
            $two close
        }

        # Two tenants and the administrator use the same key names. Everything
        # a tenant reads must be its own, and nobody else may see a change.
        set one [tenant_client [fresh_namespace ns-one]]
        set two [tenant_client [fresh_namespace ns-two]]
        set clients [list r $one $two]
        set long [string repeat k 40]

        test {Tenants with the same key names do not see each other} {
            foreach key [list k $long {}] {
                set id 0
                foreach client $clients {$client set $key [incr id]}
                set id 0
                foreach client $clients {
                    assert_equal [incr id] [$client get $key]
                    assert_equal [list $id {}] [$client mget $key none]
                }
                $one del $key
                assert_equal {1} [r get $key]
                assert_equal {} [$one get $key]
                assert_equal {3} [$two get $key]
                assert_equal {1 0 1} [list [r exists $key] [$one exists $key] [$two exists $key]]
            }
            foreach client $clients {$client flushdb}
        }

        test {KEYS, SCAN and DBSIZE cover the client's namespace only} {
            r set admin:key 1
            $one mset one:a 1 one:b 1
            $two set two:key 1
            foreach {client keys} [list $one {one:a one:b} $two {two:key}] {
                assert_equal $keys [lsort [$client keys *]]
                assert_equal $keys [lsort [lindex [$client scan 0 count 100] 1]]
                assert_equal [llength $keys] [$client dbsize]
            }
            assert_equal {one:a} [$one keys *:a]
            assert_equal {} [$one keys two:*]
        }

        test {KEYS, SCAN and DBSIZE of a script cover the client's namespace only} {
            foreach {client keys} [list $one {one:a one:b} $two {two:key}] {
                assert_equal $keys [lsort [$client eval {return redis.call('KEYS', '*')} 0]]
                assert_equal $keys [lsort [$client eval {return redis.call('SCAN', '0', 'COUNT', '100')[2]} 0]]
                assert_equal [llength $keys] [$client eval {return redis.call('DBSIZE')} 0]
            }
            # A script of the administrator that follows is not affected.
            assert_equal {admin:key} [r eval {return redis.call('KEYS', '*')} 0]
        }

        test {KEYS finds the keys whatever bytes the namespace's prefix has} {
            # Each FLUSHDB changes the prefix, the last byte of which counts up.
            set client [tenant_client [fresh_namespace ns-bytes]]
            for {set i 0} {$i < 130} {incr i} {
                $client flushdb
                $client mset k1 v k2 v other v
                assert_equal {k1 k2 other} [lsort [$client keys *]] "round $i"
                assert_equal {k1 k2} [lsort [$client keys k*]] "round $i"
                assert_equal {k2} [$client keys k2] "round $i"
                assert_equal {k1 k2} \
                    [lsort [lindex [$client scan 0 match k* count 1000] 1]] "round $i"
            }
            $client close
            r namespace del ns-bytes
        }

        test {A script reads and writes the client's namespace only} {
            r set key admin
            $one set key one
            assert_equal {one} [$one eval {return redis.call('GET', KEYS[1])} 1 key]
            $one eval {return redis.call('SET', KEYS[1], ARGV[1])} 1 key changed
            $one eval {return redis.call('MSET', 'x', '1', 'y', '2')} 0
            assert_equal {changed 1 2} [$one mget key x y]
            assert_equal {admin {} {}} [r mget key x y]
            assert_equal {{} {} {}} [$two mget key x y]
        }

        test {SELECT is refused in a namespace, also in a script} {
            assert_error {*SELECT*} {$one select 1}
            assert_error {*SELECT*} {$one eval {return redis.call('SELECT', '1')} 0}
        }

        test {Replies name a key as the client does} {
            foreach client $clients {
                foreach key [list l $long] {
                    $client rpush $key a b c d e
                    assert_equal [list $key a] [$client lmpop 2 none $key left]
                    assert_equal [list $key b] [$client blmpop 1 2 none $key left]
                    assert_equal [list $key c] [$client blpop none $key 1]
                    assert_equal [list $key e] [$client brpop none $key 1]
                    assert_equal [list $key d] [$client lmpop 1 $key right]
                    $client zadd z$key 1 a 2 b
                    assert_equal [list z$key {{a 1}}] [$client zmpop 2 none z$key min]
                    assert_equal [list z$key {{b 2}}] [$client zmpop 1 z$key max]
                }
            }
        }

        test {A blocked client is woken by its own namespace only} {
            set blocked [plain_client]
            $blocked auth [r namespace get ns-one]
            $blocked deferred 1
            $blocked blpop queue 5
            after 200
            r rpush queue admin
            $two rpush queue two
            after 200
            $one rpush queue one
            assert_equal {queue one} [$blocked read]
            assert_equal {admin two} [list [r lpop queue] [$two lpop queue]]
            $blocked close
        }

        test {Commands with several keys stay in the namespace} {
            foreach client $clients {$client flushdb}
            set id 0
            foreach client $clients {
                incr id
                $client sadd s1 a b $id
                $client sadd s2 b c $id
                $client zadd z1 1 a $id b
                $client zadd z2 1 b
                $client set bits $id
                $client rpush list $id x
            }
            set id 0
            foreach client $clients {
                incr id
                assert_equal [lsort [list b $id]] [lsort [$client sinter s1 s2]]
                assert_equal 2 [$client sinterstore dst s1 s2]
                assert_equal 4 [$client sunionstore dst s1 s2]
                assert_equal 1 [$client sdiffstore dst s1 s2]
                assert_equal {a} [$client smembers dst]
                assert_equal 1 [$client smove s1 s2 a]
                assert_equal 2 [$client zunionstore zdst 2 z1 z2]
                assert_equal [incr id 0] [expr {[$client zscore zdst b] - 1}]
                assert_equal 1 [$client zinterstore zdst 2 z1 z2]
                assert_equal 1 [$client zdiffstore zdst 2 z1 z2]
                assert_equal 2 [$client zrangestore zdst z1 0 -1]
                assert_equal 1 [$client bitop not bdst bits]
                assert_equal 1 [$client bitop not bdst bdst]
                assert_equal $id [$client get bdst]
                assert_equal x [$client rpoplpush list list2]
                assert_equal $id [$client lmove list list2 left right]
                assert_equal [list x $id] [$client lrange list2 0 -1]
                assert_equal 0 [$client msetnx bits 9 other 9]
                assert_equal 0 [$client exists other]
            }
        }

        test {SORT reads and writes the client's namespace only} {
            set orders [list r {3 2 1} $one {2 1 3} $two {1 3 2}]
            set id 0
            foreach {client order} $orders {
                incr id
                $client del list
                $client rpush list 1 2 3
                set weight 0
                foreach n $order {
                    $client mset w_$n [incr weight] v_$n $id-$n
                    $client hset h_$n f $id:$n
                }
            }
            set id 0
            foreach {client order} $orders {
                incr id
                set values {}
                set fields {}
                foreach n $order {lappend values $id-$n; lappend fields $id:$n}
                assert_equal $order [$client sort list by w_*]
                assert_equal $values [$client sort list by w_* get v_*]
                assert_equal $fields [$client sort list by w_* get h_*->f]
                assert_equal 3 [$client sort list by w_* get v_* store sorted]
                assert_equal $values [$client lrange sorted 0 -1]
            }
        }

        test {MULTI stays in the namespace} {
            foreach client $clients {$client flushdb}
            set id 0
            foreach client $clients {
                incr id
                $client multi
                $client set $long $id
                $client get $long
                $client mset m1 $id m2 $id
                $client mget m1 m2 $long
                $client rpush l $id
                $client lmpop 1 l left
                $client zadd z $id m
                $client zscan z 0
                $client keys m*
                assert_equal [list OK $id OK [list $id $id $id] 1 [list l $id] 1 [list 0 [list m $id]] {m1 m2}] \
                    [lreplace [set reply [$client exec]] end end [lsort [lindex $reply end]]]
            }
            assert_equal {1 2 3} [list [r get $long] [$one get $long] [$two get $long]]
        }

        test {WATCH notices changes in the namespace only} {
            $one watch $long
            r set $long changed
            $two set $long changed
            $one multi
            $one set result 1
            assert_equal {OK} [$one exec]

            set other [plain_client]
            $other auth [r namespace get ns-one]
            $one watch $long
            $other set $long changed
            $one multi
            $one set result 2
            assert_equal {} [$one exec]
            assert_equal {1} [$one get result]
            $other close
        }

        test {A transaction of BEGIN stays in the namespace} {
            foreach client $clients {$client begin}
            set id 0
            foreach client $clients {
                incr id
                $client set tx $id
                $client mset tx1 $id tx2 $id
                assert_equal [list $id $id $id] [$client mget tx tx1 tx2]
            }
            foreach client $clients {$client commit}
            assert_equal {1 2 3} [list [r get tx] [$one get tx] [$two get tx]]
        }

        foreach client $clients {$client flushdb}
        $one close
        $two close

        foreach name {ns-refresh ns-del ns-again ns-token ns-other ns-gone ns-flush ns-one ns-two} {
            catch {r namespace del $name}
        }
    }
}
