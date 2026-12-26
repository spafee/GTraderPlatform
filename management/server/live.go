package main

import (
	"context"
	"time"

	"github.com/coder/websocket"
	"github.com/gin-gonic/gin"
)

// A common cadence avoids leaking another account's activity. Only a tick
// crosses the socket. The actual projection is always read through scoped,
// versioned HTTP queries. No business command is accepted on this channel.
func (a *sessions) live(c *gin.Context) {
	p := actor(c)
	if !p.Can("accounts.read") && !p.Can("trades.read") && !p.Can("monitor.read") && !p.Can("funds.read") {
		fail(c, 403, "缺少订阅权限")
		return
	}
	if c.GetHeader("Origin") == "" {
		fail(c, 403, "缺少订阅来源")
		return
	}
	ws, err := websocket.Accept(c.Writer, c.Request, nil)
	if err != nil {
		return
	}
	defer ws.CloseNow()
	ctx := ws.CloseRead(c.Request.Context())
	ticker := time.NewTicker(5 * time.Second)
	defer ticker.Stop()
	token, _ := c.Cookie(cookieName)
	for {
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
			a.mu.Lock()
			active, ok := a.active[token]
			a.mu.Unlock()
			if !ok || !time.Now().Before(active.expires) {
				_ = ws.Close(websocket.StatusPolicyViolation, "session expired")
				return
			}
			deadline, cancel := context.WithTimeout(ctx, 3*time.Second)
			_, version, _, e := a.resolve(deadline, p.Username, false)
			if e != nil || version != active.grantVersion {
				cancel()
				_ = ws.Close(websocket.StatusPolicyViolation, "session expired")
				return
			}
			err = ws.Write(deadline, websocket.MessageText, []byte(time.Now().UTC().Format(time.RFC3339Nano)))
			cancel()
			if err != nil {
				return
			}
		}
	}
}
