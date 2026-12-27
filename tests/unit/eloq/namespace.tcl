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

        foreach name {ns-refresh ns-del ns-again ns-token ns-other ns-gone ns-flush} {
            catch {r namespace del $name}
        }
    }
}
