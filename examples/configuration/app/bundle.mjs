export default {
  fetch(request, env) {
    return Response.json({
      env: env.APP_ENV,
      path: new URL(request.url).pathname,
    });
  },
};
