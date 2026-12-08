package integrationtest

import (
	"bytes"
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/pem"
	"fmt"
	"io"
	"maps"
	"math/big"
	"net"
	"net/http"
	"os"
	"path/filepath"

	"regexp"
	"runtime"
	"strings"
	"sync"
	"testing"
	"time"

	"pyroscope-dotnet-integration-test/api/querier"
	"pyroscope-dotnet-integration-test/dockertest"
	"pyroscope-dotnet-integration-test/pyroscope/model"
	"pyroscope-dotnet-integration-test/require"
)

func startPyroscope(t *testing.T, net *dockertest.Network) string {
	t.Helper()
	c := dockertest.StartContainer(t, dockertest.ContainerRequest{
		Image: "grafana/pyroscope:2.4.1@sha256:8ade8d37ac58c20aca0054360fbcdef956a8242f48ad68e0ec67757f21d48e28",
		Cmd: []string{
			"-architecture.storage=v2",
			"-write-path=segment-writer",
			"-validation.disable-label-sanitization=true",
			"-segment-writer.min-ready-duration=0s",
			"-segment-writer.readiness-check-ring-health=false",
			"-metastore.min-ready-duration=0s",
		},
		ExposedPorts:   []string{"4040/tcp"},
		Network:        net.Name,
		NetworkAliases: []string{"pyroscope"},
		WaitFor:        dockertest.WaitForHTTP("/ready", "4040/tcp", 60*time.Second),
	})
	return fmt.Sprintf("http://%s", c.HostPort(t, "4040/tcp"))
}

func buildAppImage(t *testing.T, libcType, version string, otel bool) string {
	t.Helper()
	tag := fmt.Sprintf("rideshare-app-%s:integration-test-%s", libcType, version)
	if otel {
		tag = fmt.Sprintf("rideshare-app-%s-otel:integration-test-%s", libcType, version)
	}
	dockertest.BuildImage(t, dockertest.BuildRequest{
		Context:    repoRoot(),
		Dockerfile: filepath.Join(repoRoot(), appDockerfile(otel)),
		Platform:   dockerPlatform(),
		Tag:        tag,
		BuildArgs: map[string]string{
			"PYROSCOPE_SDK_IMAGE": profilerImageTag(libcType),
			"SDK_VERSION":         version,
			"SDK_IMAGE_SUFFIX":    sdkImageSuffix(libcType, version),
		},
	})
	return tag
}

func startAppWithEnv(t *testing.T, net *dockertest.Network, pyroscopeURL, libcType, version string, otel bool, extraEnv map[string]string) string {
	t.Helper()
	url, _ := startAppContainerWithEnv(t, net, pyroscopeURL, libcType, version, otel, extraEnv)
	return url
}

// startAppContainerWithEnv is startAppWithEnv plus the container handle, for
// tests that need to read what the profiler wrote to the container's streams.
// The handle is nil on Windows, where the app runs on the host rather than in
// a container.
func startAppContainerWithEnv(t *testing.T, net *dockertest.Network, pyroscopeURL, libcType, version string, otel bool, extraEnv map[string]string) (string, *dockertest.Container) {
	t.Helper()
	svcName := rideshareServiceName(libcType, version, otel)
	if runtime.GOOS == "windows" {
		return startHostApp(t, version, otel, svcName, pyroscopeURL, extraEnv), nil
	}
	ensureProfilerImage(t, libcType)
	image := buildAppImage(t, libcType, version, otel)
	env := map[string]string{
		"REGION":                     "us-east",
		"PYROSCOPE_APPLICATION_NAME": svcName,
		"PYROSCOPE_SERVER_ADDRESS":   "http://pyroscope:4040",
		"DD_TRACE_DEBUG":             "true",
	}
	for k, v := range extraEnv {
		env[k] = v
	}
	c := dockertest.StartContainer(t, dockertest.ContainerRequest{
		Image:          image,
		Platform:       dockerPlatform(),
		Network:        net.Name,
		NetworkAliases: []string{"rideshare"},
		Env:            env,
		ExposedPorts:   []string{"5000/tcp"},
		WaitFor:        dockertest.WaitForHTTP("/healthz", "5000/tcp", 120*time.Second),
	})
	return fmt.Sprintf("http://%s", c.HostPort(t, "5000/tcp")), c
}

func startApp(t *testing.T, net *dockertest.Network, pyroscopeURL, libcType, version string, otel bool) string {
	t.Helper()
	return startAppWithEnv(t, net, pyroscopeURL, libcType, version, otel, nil)
}

// runLoadGenerator cycles through /bike, /scooter, /car requests in a goroutine
// until ctx is cancelled.
func runLoadGenerator(ctx context.Context, t *testing.T, appBaseURL string) {
	t.Helper()
	vehicles := []string{"bike", "scooter", "car"}
	go func() {
		client := &http.Client{Timeout: 10 * time.Second}
		i := 0
		for {
			select {
			case <-ctx.Done():
				return
			default:
			}
			vehicle := vehicles[i%len(vehicles)]
			i++
			url := appBaseURL + "/" + vehicle
			resp, err := client.Get(url)
			if err == nil {
				_ = resp.Body.Close()
			}
			select {
			case <-ctx.Done():
				return
			case <-time.After(300 * time.Millisecond):
			}
		}
	}()
}

func queryProfile(t *testing.T, pyroscopeURL string, labelSelector string, profileTypeID string) (string, error) {
	t.Helper()
	qc := querier.NewClient(http.DefaultClient, pyroscopeURL)

	to := time.Now()
	from := to.Add(-1 * time.Hour)
	maxNodes := int64(65536)
	resp, err := qc.SelectMergeStacktraces(context.Background(),
		&querier.SelectMergeStacktracesRequest{
			ProfileTypeID: profileTypeID,
			Start:         from.UnixMilli(),
			End:           to.UnixMilli(),
			LabelSelector: labelSelector,
			MaxNodes:      &maxNodes,
			Format:        querier.ProfileFormat_PROFILE_FORMAT_TREE,
		})
	if err != nil {
		return "", err
	}
	if len(resp.Tree) == 0 {
		return "", nil
	}
	tt, err := model.UnmarshalTree(resp.Tree)
	if err != nil {
		return "", err
	}
	buf := bytes.NewBuffer(nil)
	tt.WriteCollapsed(buf)
	return buf.String(), nil
}

const pyroscopeDotnetScopeName = "com.grafana.pyroscope/dotnet"

type labelMatcher struct {
	name  string
	value string
}

func profileLabelSelector(labels ...labelMatcher) string {
	parts := []string{fmt.Sprintf(`"otel.scope.name"=%q`, pyroscopeDotnetScopeName)}
	for _, label := range labels {
		parts = append(parts, fmt.Sprintf(`%s=%q`, label.name, label.value))
	}
	return "{" + strings.Join(parts, ",") + "}"
}

// frameContains checks that the collapsed stack output contains a frame where
// the class name and method name both match. The .NET profiler emits frames in
// the format:
//
//	Namespace!ClassName<Generics>.MethodName<MethodGenerics>
//
// The "!" separates namespace from type; "." separates type from method.
// Frames within a stack are separated by semicolons; stacks are separated by newlines.
func frameContains(collapsed, className, methodName string) bool {
	pattern := `(?:^|!)` + regexp.QuoteMeta(className) + `(?:<[^>]*>)?\.` + regexp.QuoteMeta(methodName) + `(?:<|;|\s|$)`
	re := regexp.MustCompile(pattern)
	for _, line := range strings.Split(collapsed, "\n") {
		for _, frame := range strings.Split(line, ";") {
			if re.MatchString(frame) {
				return true
			}
		}
	}
	return false
}

type vehicleCheck struct {
	vehicle        string
	expectedFrames [][2]string // each entry is [className, methodName]
}

// Preserve the last query result so a missing frame is distinguishable from
// an empty profile or a server error when an eventual assertion times out.
func recordProfileOnFailure(t *testing.T) func(string, error) {
	var mu sync.Mutex
	var collapsed string
	var queryErr error
	t.Cleanup(func() {
		if t.Failed() {
			mu.Lock()
			defer mu.Unlock()
			t.Logf("last profile query error: %v\nlast collapsed profile:\n%s", queryErr, collapsed)
		}
	})
	return func(profile string, err error) {
		mu.Lock()
		defer mu.Unlock()
		collapsed, queryErr = profile, err
	}
}

func runRideshareProfileTest(t *testing.T, libcType, version string, otel bool) {
	ctx, cancel := context.WithCancel(context.Background())
	t.Cleanup(cancel)

	net := dockertest.CreateNetwork(t)

	pyroscopeURL := startPyroscope(t, net)
	appBaseURL := startApp(t, net, pyroscopeURL, libcType, version, otel)
	runLoadGenerator(ctx, t, appBaseURL)

	svcName := rideshareServiceName(libcType, version, otel)

	checks := []vehicleCheck{
		{
			vehicle: "bike",
			expectedFrames: [][2]string{
				{"OrderService", "FindNearestVehicle"},
			},
		},
		{
			vehicle: "scooter",
			expectedFrames: [][2]string{
				{"OrderService", "FindNearestVehicle"},
			},
		},
		{
			vehicle: "car",
			expectedFrames: [][2]string{
				{"OrderService", "FindNearestVehicle"},
				{"OrderService", "CheckDriverAvailability"},
			},
		},
	}

	for _, check := range checks {
		check := check
		t.Run(check.vehicle, func(t *testing.T) {
			labelSelector := profileLabelSelector(
				labelMatcher{"service_name", svcName},
				labelMatcher{"vehicle", check.vehicle},
			)
			var lastCollapsed string
			var lastErr error
			recordProfile := recordProfileOnFailure(t)
			require.Eventually(t, func() bool {
				lastCollapsed, lastErr = queryProfile(t, pyroscopeURL, labelSelector, "process_cpu:cpu:nanoseconds:cpu:nanoseconds")
				recordProfile(lastCollapsed, lastErr)
				if lastErr != nil || lastCollapsed == "" {
					return false
				}
				for _, f := range check.expectedFrames {
					if !frameContains(lastCollapsed, f[0], f[1]) {
						return false
					}
				}
				return true
			}, 3*time.Minute, 5*time.Second)
		})
	}
}

func TestRideshareProfiles(t *testing.T) {
	runRideshareProfileTest(t, envLibcType(), envDotnetVersion(), false)
}

func TestRideshareProfilesWithOTEL(t *testing.T) {
	if runtime.GOARCH == "arm64" {
		t.Skip("ARM64 requires the main profiler slot and cannot run as a notification profiler alongside OTEL")
	}
	runRideshareProfileTest(t, envLibcType(), envDotnetVersion(), true)
}

// loopbackRetryWindow bounds how long getOK/postOK retry transient transport
// errors: on busy runners the loopback connection can be reset or briefly
// refused under load (keep-alive reuse races, accept-backlog RSTs, the app
// pausing while the profiler reconfigures on a toggle). The toggle tests assert
// the app survives toggling, not that every TCP connection does, so we retry
// rather than fail; a genuine crash still surfaces via the final reachability
// check. ~6s proved too tight in CI, so the window is generous.
const loopbackRetryWindow = 30 * time.Second

func doWithRetry(t *testing.T, desc string, do func() (*http.Response, error)) *http.Response {
	t.Helper()
	var resp *http.Response
	var err error
	deadline := time.Now().Add(loopbackRetryWindow)
	for attempt := 1; ; attempt++ {
		resp, err = do()
		if err == nil {
			return resp
		}
		if time.Now().After(deadline) {
			break
		}
		t.Logf("%s failed (attempt %d), retrying: %v", desc, attempt, err)
		time.Sleep(2 * time.Second)
	}
	t.Fatalf("%s: %v", desc, err)
	return nil
}

func postOK(t *testing.T, client *http.Client, url string) *http.Response {
	t.Helper()
	return doWithRetry(t, "POST "+url, func() (*http.Response, error) {
		return client.Post(url, "text/plain", nil)
	})
}

func getOK(t *testing.T, client *http.Client, url string) *http.Response {
	t.Helper()
	return doWithRetry(t, "GET "+url, func() (*http.Response, error) {
		return client.Get(url)
	})
}

func TestDynamicCpuToggleDoesNotCrash(t *testing.T) {
	net := dockertest.CreateNetwork(t)

	pyroscopeURL := startPyroscope(t, net)
	appBaseURL := startAppWithEnv(t, net, pyroscopeURL, envLibcType(), envDotnetVersion(), false, map[string]string{
		"PYROSCOPE_PROFILING_ENABLED":            "true",
		"PYROSCOPE_PROFILING_CPU_ENABLED":        "true",
		"PYROSCOPE_PROFILING_WALLTIME_ENABLED":   "true",
		"PYROSCOPE_PROFILING_ALLOCATION_ENABLED": "true",
		"PYROSCOPE_PROFILING_CONTENTION_ENABLED": "true",
		"PYROSCOPE_PROFILING_EXCEPTION_ENABLED":  "true",
	})
	client := &http.Client{Timeout: 30 * time.Second}

	warmupResp := getOK(t, client, appBaseURL+"/bike")
	require.Equal(t, http.StatusOK, warmupResp.StatusCode)
	_ = warmupResp.Body.Close()

	disableURL := appBaseURL + "/profiling?cpu=false&allocation=false&contention=false&exception=false"
	enableURL := appBaseURL + "/profiling?cpu=true"

	for i := 0; i < 3; i++ {
		resp := postOK(t, client, disableURL)
		_, _ = io.ReadAll(resp.Body)
		_ = resp.Body.Close()
		require.Equal(t, http.StatusOK, resp.StatusCode)

		for j := 0; j < 20; j++ {
			loadResp := getOK(t, client, appBaseURL+"/car")
			_ = loadResp.Body.Close()
			require.Equal(t, http.StatusOK, loadResp.StatusCode)
		}

		resp = postOK(t, client, enableURL)
		_, _ = io.ReadAll(resp.Body)
		_ = resp.Body.Close()
		require.Equal(t, http.StatusOK, resp.StatusCode)
	}

	require.Eventually(t, func() bool {
		resp, err := client.Get(appBaseURL + "/car")
		if err != nil {
			return false
		}
		_ = resp.Body.Close()
		return resp.StatusCode == http.StatusOK
	}, 30*time.Second, time.Second, "rideshare app is not reachable after dynamic CPU toggling")
}

func TestDynamicCpuProfilingToggleAffectsProfileData(t *testing.T) {
	net := dockertest.CreateNetwork(t)

	pyroscopeURL := startPyroscope(t, net)
	appName := fmt.Sprintf("rideshare.dynamic-cpu-toggle.%d", time.Now().UnixNano())
	appBaseURL := startAppWithEnv(t, net, pyroscopeURL, envLibcType(), envDotnetVersion(), false, map[string]string{
		"PYROSCOPE_APPLICATION_NAME":             appName,
		"PYROSCOPE_PROFILING_ENABLED":            "true",
		"PYROSCOPE_PROFILING_CPU_ENABLED":        "true",
		"PYROSCOPE_PROFILING_WALLTIME_ENABLED":   "true",
		"PYROSCOPE_PROFILING_ALLOCATION_ENABLED": "true",
		"PYROSCOPE_PROFILING_CONTENTION_ENABLED": "true",
		"PYROSCOPE_PROFILING_EXCEPTION_ENABLED":  "true",
	})
	client := &http.Client{Timeout: 30 * time.Second}

	disableResp := postOK(t, client, appBaseURL+"/profiling?cpu=false")
	require.Equal(t, http.StatusOK, disableResp.StatusCode)
	_ = disableResp.Body.Close()

	labelSelector := profileLabelSelector(
		labelMatcher{"service_name", appName},
		labelMatcher{"vehicle", "bike"},
	)
	// SetCPUTrackingEnabled toggles the whole stack sampler, so wall-time
	// sampling must stop and resume together with CPU sampling.
	profileTypeIDs := []string{
		"process_cpu:cpu:nanoseconds:cpu:nanoseconds",
		"wall:wall:nanoseconds:cpu:nanoseconds",
	}
	require.Never(t, func() bool {
		resp, err := client.Get(appBaseURL + "/bike")
		if err != nil {
			t.Logf("bike request failed while CPU disabled: %v", err)
			return false
		}
		_ = resp.Body.Close()
		if resp.StatusCode != http.StatusOK {
			t.Logf("bike request returned status %d while CPU disabled", resp.StatusCode)
			return false
		}

		for _, profileTypeID := range profileTypeIDs {
			collapsed, err := queryProfile(t, pyroscopeURL, labelSelector, profileTypeID)
			if err != nil {
				t.Logf("%s profile query failed while CPU disabled: %v", profileTypeID, err)
				continue
			}
			if collapsed != "" {
				t.Logf("unexpected %s profile data while CPU disabled:\n%s", profileTypeID, collapsed)
				return true
			}
		}
		return false
	}, 45*time.Second, 5*time.Second, "expected no CPU or wall profile data while CPU profiling is disabled")

	enableResp := postOK(t, client, appBaseURL+"/profiling?cpu=true")
	require.Equal(t, http.StatusOK, enableResp.StatusCode)
	_ = enableResp.Body.Close()

	for _, profileTypeID := range profileTypeIDs {
		var lastCollapsed string
		var lastErr error
		recordProfile := recordProfileOnFailure(t)
		require.Eventually(t, func() bool {
			resp, err := client.Get(appBaseURL + "/bike")
			if err != nil {
				lastErr = err
				return false
			}
			_ = resp.Body.Close()
			if resp.StatusCode != http.StatusOK {
				lastErr = fmt.Errorf("bike request returned status %d", resp.StatusCode)
				return false
			}

			lastCollapsed, lastErr = queryProfile(t, pyroscopeURL, labelSelector, profileTypeID)
			recordProfile(lastCollapsed, lastErr)
			if lastErr != nil || lastCollapsed == "" {
				return false
			}
			return frameContains(lastCollapsed, "OrderService", "FindNearestVehicle")
		}, 2*time.Minute, 5*time.Second, "expected %s profile data after CPU profiling is re-enabled", profileTypeID)
	}
}

func TestDynamicAllocationProfilingToggleAffectsProfileData(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	t.Cleanup(cancel)

	net := dockertest.CreateNetwork(t)
	pyroscopeURL := startPyroscope(t, net)
	appName := fmt.Sprintf("rideshare.dynamic-alloc-toggle.%d", time.Now().UnixNano())
	appBaseURL := startAppWithEnv(t, net, pyroscopeURL, envLibcType(), envDotnetVersion(), false, map[string]string{
		"PYROSCOPE_APPLICATION_NAME":             appName,
		"PYROSCOPE_PROFILING_ENABLED":            "true",
		"PYROSCOPE_PROFILING_ALLOCATION_ENABLED": "true",
		"DD_PROFILING_UPLOAD_PERIOD":             "10",
	})
	client := &http.Client{Timeout: 30 * time.Second}

	// Disable before generating /alloc load: AllocWork frames must not show up
	// while allocation tracking is off (AllocationTick before .NET 10,
	// AllocationSampled on .NET 10+).
	disableResp := postOK(t, client, appBaseURL+"/profiling?allocation=false")
	require.Equal(t, http.StatusOK, disableResp.StatusCode)
	_ = disableResp.Body.Close()

	runAllocLoadGenerator(ctx, t, appBaseURL)

	labelSelector := profileLabelSelector(labelMatcher{"service_name", appName})
	require.Never(t, func() bool {
		collapsed, err := queryProfile(t, pyroscopeURL, labelSelector, allocationProfileTypeID)
		if err != nil {
			t.Logf("allocation profile query failed while allocation disabled: %v", err)
			return false
		}
		if frameContains(collapsed, "AllocWork", "Allocate") {
			t.Logf("unexpected allocation profile data while allocation disabled:\n%s", collapsed)
			return true
		}
		return false
	}, 45*time.Second, 5*time.Second, "expected no AllocWork allocation samples while allocation profiling is disabled")

	enableResp := postOK(t, client, appBaseURL+"/profiling?allocation=true")
	require.Equal(t, http.StatusOK, enableResp.StatusCode)
	_ = enableResp.Body.Close()

	recordProfile := recordProfileOnFailure(t)
	require.Eventually(t, func() bool {
		collapsed, err := queryProfile(t, pyroscopeURL, labelSelector, allocationProfileTypeID)
		recordProfile(collapsed, err)
		if err != nil || collapsed == "" {
			return false
		}
		return frameContains(collapsed, "AllocWork", "Allocate")
	}, allocationProfileWait, 5*time.Second, "expected allocation profile data after allocation profiling is re-enabled")
}

// generateTestCerts creates a self-signed CA and a server certificate signed by
// it for the given hostname. Returns CA cert PEM, server cert PEM, server key PEM.
func generateTestCerts(t *testing.T, hostname string) (caCertPEM, serverCertPEM, serverKeyPEM []byte) {
	t.Helper()

	caKey, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	require.NoError(t, err)

	caTemplate := &x509.Certificate{
		SerialNumber:          big.NewInt(1),
		Subject:               pkix.Name{CommonName: "pyroscope-test-ca"},
		NotBefore:             time.Now().Add(-time.Minute),
		NotAfter:              time.Now().Add(24 * time.Hour),
		IsCA:                  true,
		KeyUsage:              x509.KeyUsageCertSign,
		BasicConstraintsValid: true,
	}
	caDER, err := x509.CreateCertificate(rand.Reader, caTemplate, caTemplate, &caKey.PublicKey, caKey)
	require.NoError(t, err)
	caCertPEM = pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: caDER})
	caCert, err := x509.ParseCertificate(caDER)
	require.NoError(t, err)

	serverKey, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	require.NoError(t, err)

	serverTemplate := &x509.Certificate{
		SerialNumber: big.NewInt(2),
		Subject:      pkix.Name{CommonName: hostname},
		NotBefore:    time.Now().Add(-time.Minute),
		NotAfter:     time.Now().Add(24 * time.Hour),
		KeyUsage:     x509.KeyUsageDigitalSignature,
		ExtKeyUsage:  []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
	}
	// An IP literal (Windows uses 127.0.0.1) must be in the IP SAN; a DNS name
	// (Linux uses host.docker.internal) in the DNS SAN. OpenSSL/cpp-httplib
	// verify the two differently.
	if ip := net.ParseIP(hostname); ip != nil {
		serverTemplate.IPAddresses = []net.IP{ip}
	} else {
		serverTemplate.DNSNames = []string{hostname}
	}
	serverDER, err := x509.CreateCertificate(rand.Reader, serverTemplate, caCert, &serverKey.PublicKey, caKey)
	require.NoError(t, err)
	serverCertPEM = pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: serverDER})

	serverKeyDER, err := x509.MarshalECPrivateKey(serverKey)
	require.NoError(t, err)
	serverKeyPEM = pem.EncodeToMemory(&pem.Block{Type: "EC PRIVATE KEY", Bytes: serverKeyDER})

	return
}

func startTLSProfileReceiver(t *testing.T, hostname string) (port int, caCertPEM []byte, received <-chan struct{}) {
	t.Helper()

	caCertPEM, serverCertPEM, serverKeyPEM := generateTestCerts(t, hostname)

	cert, err := tls.X509KeyPair(serverCertPEM, serverKeyPEM)
	require.NoError(t, err)

	ch := make(chan struct{}, 1)
	handler := http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		t.Logf("TLS profile receiver: %s %s", r.Method, r.URL.Path)
		if r.Header.Get("Proxy-Authorization") != "" {
			t.Errorf("TLS profile receiver: got proxy credentials meant for the proxy")
		}
		select {
		case ch <- struct{}{}:
		default:
		}
		w.WriteHeader(http.StatusOK)
	})

	ln, err := tls.Listen("tcp", "0.0.0.0:0", &tls.Config{
		Certificates: []tls.Certificate{cert},
	})
	require.NoError(t, err)

	srv := &http.Server{Handler: handler}
	go func() { _ = srv.Serve(ln) }()
	t.Cleanup(func() { _ = srv.Close() })

	port = ln.Addr().(*net.TCPAddr).Port
	received = ch
	return
}

// hostDockerInternalExtraHost returns the --add-host entry that makes
// host.docker.internal reachable from inside a container.
//
// On macOS (Docker Desktop / OrbStack) host.docker.internal is configured
// automatically by the runtime, so no extra entry is needed.
// On Linux the hostname is not injected by default; we map it to the Docker
// bridge gateway, which is the address containers use to reach the host.
func hostDockerInternalExtraHost(t *testing.T) string {
	t.Helper()
	if runtime.GOOS != "linux" {
		return ""
	}
	return "host.docker.internal:" + dockertest.BridgeGatewayIP(t)
}

func startAppForTLSTest(t *testing.T, libcType, version, svcName, serverAddress string, caCertPEM []byte, extraEnv map[string]string) string {
	t.Helper()
	if runtime.GOOS == "windows" {
		// The profiler honors SSL_CERT_FILE for a custom CA (see
		// PyroscopePprofSink); point it at the test CA.
		caPath := filepath.Join(t.TempDir(), "ca.crt")
		if err := os.WriteFile(caPath, caCertPEM, 0o644); err != nil {
			t.Fatalf("writing CA cert: %v", err)
		}
		env := map[string]string{"SSL_CERT_FILE": caPath}
		maps.Copy(env, extraEnv)
		return startHostApp(t, version, false, svcName, serverAddress, env)
	}
	ensureProfilerImage(t, libcType)
	image := buildAppImage(t, libcType, version, false)

	extraHost := hostDockerInternalExtraHost(t)
	var extraHosts []string
	if extraHost != "" {
		extraHosts = []string{extraHost}
	}

	env := map[string]string{
		"REGION":                     "us-east",
		"PYROSCOPE_APPLICATION_NAME": svcName,
		"PYROSCOPE_SERVER_ADDRESS":   serverAddress,
		"DD_TRACE_DEBUG":             "true",
	}
	maps.Copy(env, extraEnv)

	c := dockertest.StartContainer(t, dockertest.ContainerRequest{
		Image:      image,
		Platform:   dockerPlatform(),
		Env:        env,
		ExtraHosts: extraHosts,
		Files: []dockertest.ContainerFile{
			{
				Reader:        bytes.NewReader(caCertPEM),
				ContainerPath: "/tmp/ca.crt",
			},
		},
		PostStart: [][]string{
			{"sh", "-c", "cat /tmp/ca.crt >> /etc/ssl/cert.pem"},
		},
		ExposedPorts: []string{"5000/tcp"},
		WaitFor:      dockertest.WaitForHTTP("/healthz", "5000/tcp", 120*time.Second),
	})
	return fmt.Sprintf("http://%s", c.HostPort(t, "5000/tcp"))
}

func runTLSProfileUploadTest(t *testing.T, libcType, version string) {
	ctx, cancel := context.WithCancel(context.Background())
	t.Cleanup(cancel)

	hostname := "host.docker.internal"
	if runtime.GOOS == "windows" {
		// The app is a host process; it reaches the in-test receiver directly.
		hostname = "127.0.0.1"
	}
	port, caCertPEM, received := startTLSProfileReceiver(t, hostname)
	serverAddress := fmt.Sprintf("https://%s:%d", hostname, port)

	appBaseURL := startAppForTLSTest(t, libcType, version, "tls-test-app", serverAddress, caCertPEM, nil)
	runLoadGenerator(ctx, t, appBaseURL)

	select {
	case <-received:
		t.Logf("profile received over TLS (%s, .NET %s)", libcType, version)
	case <-time.After(3 * time.Minute):
		t.Fatalf("timed out waiting for TLS profile upload (%s, .NET %s)", libcType, version)
	}
}

func TestTLSProfileUpload(t *testing.T) {
	runTLSProfileUploadTest(t, envLibcType(), envDotnetVersion())
}
